#include "ScreenCapture.h"
#include "../Core/Diagnostics.h"
#include <turbojpeg.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <cstring>
#include <vector>
#include <algorithm>
#include <iostream>
#include <chrono>
#include <atomic>
#include <cstdio>

namespace {
    bool g_isInitialized = false;
    bool g_useDxgi = false;

    // TurboJPEG shared handle
    tjhandle g_tjCompressor = nullptr;
    unsigned char* g_jpegBuf = nullptr;
    unsigned long g_jpegBufSize = 0;

    // ==========================================
    // CỐ ĐỊNH CHẤT LƯỢNG MỨC VỪA PHẢI (BALANCED) & TIẾT KIỆM BĂNG THÔNG
    // ==========================================
    std::atomic<uint8_t> g_qualityPreset(Protocol::QUALITY_BALANCED);
    std::atomic<uint8_t> g_targetFps(30);
    std::atomic<bool> g_forceFullFrame(false);
    bool g_needsRefinement = false;
    std::chrono::steady_clock::time_point g_lastMotionTime = std::chrono::steady_clock::now();

    struct CompressionConfig {
        int quality;
        int subsamp;
    };

    // Mức nén chuẩn cân bằng tối ưu: Chất lượng 65, lấy mẫu màu TJSAMP_420 (YUV 4:2:0)
    // Giữ hình ảnh và văn bản rõ nét, đồng thời tiết kiệm tối đa băng thông mạng (~1.5-2.5 Mbps ở 30 FPS)
    CompressionConfig GetCompressionConfig(int changedArea, int totalPixels) {
        uint8_t preset = g_qualityPreset.load(std::memory_order_acquire);
        switch (preset) {
            case Protocol::QUALITY_LOW:
                return { 45, TJSAMP_420 };
            case Protocol::QUALITY_HIGH:
                return { 80, TJSAMP_420 };
            case Protocol::QUALITY_BALANCED:
            case Protocol::QUALITY_AUTO:
            default: {
                const double changeRatio = (totalPixels > 0)
                    ? static_cast<double>(changedArea) / static_cast<double>(totalPixels)
                    : 1.0;
                // Khi vùng thay đổi lớn, ưu tiên độ trễ thấp hơn độ nét tuyệt đối.
                if (changeRatio >= 0.50) return { 45, TJSAMP_420 };
                if (changeRatio >= 0.25) return { 50, TJSAMP_420 };
                if (changeRatio >= 0.10) return { 55, TJSAMP_420 };
                return { 65, TJSAMP_420 };
            }
        }
    }

    // Nén khung hoàn thiện toàn màn hình (Progressive Refinement) sắc nét tối ưu khi dừng chuyển động
    // Chỉ kích hoạt 1 lần duy nhất khi người dùng dừng tay 150ms để chữ không bị mờ
    bool EncodeRefinementFrame(const uint32_t* pixels, int width, int height,
                               std::vector<char>& outBuffer,
                               int& outX, int& outY, int& outWidth, int& outHeight) {
        if (!pixels || width <= 0 || height <= 0 || !g_tjCompressor) return false;

        outX = 0;
        outY = 0;
        outWidth = width;
        outHeight = height;

        int compressRes = tjCompress2(
            g_tjCompressor,
            (const unsigned char*)pixels,
            width,
            width * sizeof(uint32_t),
            height,
            TJPF_BGRX,
            &g_jpegBuf,
            &g_jpegBufSize,
            TJSAMP_420,
            70, // Mức tinh chỉnh hình ảnh rõ nét vừa phải khi màn hình dừng
            TJFLAG_FASTDCT | TJFLAG_FASTUPSAMPLE
        );

        if (compressRes != 0 || !g_jpegBuf || g_jpegBufSize == 0) {
            return false;
        }

        Protocol::VideoDeltaHeader delta = { 0, 0, width, height };
        outBuffer.resize(sizeof(delta) + g_jpegBufSize);
        std::memcpy(outBuffer.data(), &delta, sizeof(delta));
        std::memcpy(outBuffer.data() + sizeof(delta), g_jpegBuf, g_jpegBufSize);
        return true;
    }

    // Forward declarations for fallback engine
    bool InitGdi();
    void CleanupGdi();
    bool CaptureGdiFrame(std::vector<char>& outBuffer, int& outX, int& outY, int& outWidth, int& outHeight);

    // ==========================================
    // 1. DIRECTX 11 DESKTOP DUPLICATION (GPU)
    // ==========================================
    ID3D11Device* g_d3dDevice = nullptr;
    ID3D11DeviceContext* g_d3dContext = nullptr;
    IDXGIOutputDuplication* g_dxgiDupl = nullptr;
    ID3D11Texture2D* g_stagingTexture = nullptr;
    int g_dxgiWidth = 0;
    int g_dxgiHeight = 0;
    std::vector<uint32_t> g_dxgiPrevPixels;
    std::chrono::steady_clock::time_point g_lastDxgiRetryTime = std::chrono::steady_clock::now();

    void CleanupDxgi() {
        g_dxgiPrevPixels.clear();
        if (g_stagingTexture) { g_stagingTexture->Release(); g_stagingTexture = nullptr; }
        if (g_dxgiDupl) { g_dxgiDupl->Release(); g_dxgiDupl = nullptr; }
        if (g_d3dContext) { g_d3dContext->Release(); g_d3dContext = nullptr; }
        if (g_d3dDevice) { g_d3dDevice->Release(); g_d3dDevice = nullptr; }
    }

    bool InitDxgi() {
        CleanupDxgi();

        // Gán thread vào Input Desktop hiện tại để đảm bảo quyền truy cập màn hình
        HDESK hInputDesk = OpenInputDesktop(0, FALSE, GENERIC_ALL);
        if (!hInputDesk) hInputDesk = OpenDesktopA("Default", 0, FALSE, GENERIC_ALL);
        if (hInputDesk) {
            SetThreadDesktop(hInputDesk);
            CloseDesktop(hInputDesk);
        }

        D3D_FEATURE_LEVEL featureLevels[] = {
            D3D_FEATURE_LEVEL_11_1,
            D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1,
            D3D_FEATURE_LEVEL_10_0
        };
        D3D_FEATURE_LEVEL featLevel;

        // 1. Tạo Direct3D 11 Hardware Device
        HRESULT hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            0,
            featureLevels,
            ARRAYSIZE(featureLevels),
            D3D11_SDK_VERSION,
            &g_d3dDevice,
            &featLevel,
            &g_d3dContext
        );

        if (FAILED(hr)) {
            // Thử WARP driver nếu Hardware Driver không khởi tạo được
            hr = D3D11CreateDevice(
                nullptr,
                D3D_DRIVER_TYPE_WARP,
                nullptr,
                0,
                featureLevels,
                ARRAYSIZE(featureLevels),
                D3D11_SDK_VERSION,
                &g_d3dDevice,
                &featLevel,
                &g_d3dContext
            );
            if (FAILED(hr)) return false;
        }

        // 2. Lấy DXGI Output 1 (Màn hình chính)
        IDXGIDevice* dxgiDevice = nullptr;
        hr = g_d3dDevice->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDevice);
        if (FAILED(hr) || !dxgiDevice) {
            CleanupDxgi();
            return false;
        }

        IDXGIAdapter* dxgiAdapter = nullptr;
        hr = dxgiDevice->GetParent(__uuidof(IDXGIAdapter), (void**)&dxgiAdapter);
        dxgiDevice->Release();
        if (FAILED(hr) || !dxgiAdapter) {
            CleanupDxgi();
            return false;
        }

        IDXGIOutput* dxgiOutput = nullptr;
        hr = dxgiAdapter->EnumOutputs(0, &dxgiOutput);
        dxgiAdapter->Release();
        if (FAILED(hr) || !dxgiOutput) {
            CleanupDxgi();
            return false;
        }

        DXGI_OUTPUT_DESC outputDesc;
        dxgiOutput->GetDesc(&outputDesc);
        g_dxgiWidth = outputDesc.DesktopCoordinates.right - outputDesc.DesktopCoordinates.left;
        g_dxgiHeight = outputDesc.DesktopCoordinates.bottom - outputDesc.DesktopCoordinates.top;

        IDXGIOutput1* dxgiOutput1 = nullptr;
        hr = dxgiOutput->QueryInterface(__uuidof(IDXGIOutput1), (void**)&dxgiOutput1);
        dxgiOutput->Release();
        if (FAILED(hr) || !dxgiOutput1) {
            CleanupDxgi();
            return false;
        }

        // 3. Khởi tạo Desktop Duplication
        hr = dxgiOutput1->DuplicateOutput(g_d3dDevice, &g_dxgiDupl);
        dxgiOutput1->Release();
        if (FAILED(hr) || !g_dxgiDupl) {
            char hrText[32] = {};
            std::snprintf(hrText, sizeof(hrText), "HRESULT=0x%08lX", static_cast<unsigned long>(hr));
            Diagnostics::LogEvent("dxgi_duplicate_output_failed", hrText);
            CleanupDxgi();
            return false;
        }

        // 4. Tạo Staging Texture (CPU readable)
        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = g_dxgiWidth;
        desc.Height = g_dxgiHeight;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

        hr = g_d3dDevice->CreateTexture2D(&desc, nullptr, &g_stagingTexture);
        if (FAILED(hr) || !g_stagingTexture) {
            CleanupDxgi();
            return false;
        }

        g_dxgiPrevPixels.clear();
        return true;
    }

        bool GrabGdiInitialSnapshot(std::vector<uint32_t>& outPixels, int width, int height) {
        if (width <= 0) width = GetSystemMetrics(SM_CXSCREEN);
        if (height <= 0) height = GetSystemMetrics(SM_CYSCREEN);
        if (width <= 0 || height <= 0) return false;
        HDC hScreenDC = GetDC(NULL);
        if (!hScreenDC) return false;

        HDC hMemDC = CreateCompatibleDC(hScreenDC);
        if (!hMemDC) {
            ReleaseDC(NULL, hScreenDC);
            return false;
        }

        BITMAPINFO bmi = {};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = width;
        bmi.bmiHeader.biHeight = -height;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void* dibBits = nullptr;
        HBITMAP hBmp = CreateDIBSection(hMemDC, &bmi, DIB_RGB_COLORS, &dibBits, NULL, 0);
        if (!hBmp || !dibBits) {
            DeleteDC(hMemDC);
            ReleaseDC(NULL, hScreenDC);
            return false;
        }

        HGDIOBJ oldBmp = SelectObject(hMemDC, hBmp);
        BitBlt(hMemDC, 0, 0, width, height, hScreenDC, 0, 0, SRCCOPY);

        outPixels.resize(width * height);
        std::memcpy(outPixels.data(), dibBits, width * height * sizeof(uint32_t));

        SelectObject(hMemDC, oldBmp);
        DeleteObject(hBmp);
        DeleteDC(hMemDC);
        ReleaseDC(NULL, hScreenDC);
        return true;
    }

    bool CaptureDxgiFrame(std::vector<char>& outBuffer, int& outX, int& outY, int& outWidth, int& outHeight) {
        if (!g_dxgiDupl || !g_stagingTexture || !g_tjCompressor) {
            // Thử tái khởi tạo DXGI định kỳ mỗi 500ms nếu trước đó bị mất quyền truy cập (UAC / Lock Screen)
            auto now = std::chrono::steady_clock::now();
            if (std::chrono::duration_cast<std::chrono::milliseconds>(now - g_lastDxgiRetryTime).count() >= 500) {
                g_lastDxgiRetryTime = now;
                if (!InitDxgi()) {
                    InitGdi();
                    return CaptureGdiFrame(outBuffer, outX, outY, outWidth, outHeight);
                }
            } else {
                InitGdi();
                return CaptureGdiFrame(outBuffer, outX, outY, outWidth, outHeight);
            }
            return false;
        }

        DXGI_OUTDUPL_FRAME_INFO frameInfo = {};
        IDXGIResource* desktopResource = nullptr;

        // Timeout 25ms: Đủ biên độ cho DWM bàn giao khung 60Hz mà không bị lỡ nhịp (tránh rớt khung hình xuống 30 FPS)
        HRESULT hr = g_dxgiDupl->AcquireNextFrame(25, &frameInfo, &desktopResource);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
            // Khi vừa kết nối hoặc màn hình tĩnh tuyệt đối, chủ động chụp 1 frame ban đầu để Manager không bị trắng màn hình
            if (g_dxgiPrevPixels.empty()) {
                g_forceFullFrame.store(false, std::memory_order_relaxed);
                if (GrabGdiInitialSnapshot(g_dxgiPrevPixels, g_dxgiWidth, g_dxgiHeight)) {
                    g_needsRefinement = false;
                    return EncodeRefinementFrame(g_dxgiPrevPixels.data(), g_dxgiWidth, g_dxgiHeight, outBuffer, outX, outY, outWidth, outHeight);
                }
            }
            if (g_forceFullFrame.exchange(false, std::memory_order_acq_rel)) {
                if (!g_dxgiPrevPixels.empty()) {
                    g_needsRefinement = false;
                    return EncodeRefinementFrame(g_dxgiPrevPixels.data(), g_dxgiWidth, g_dxgiHeight, outBuffer, outX, outY, outWidth, outHeight);
                } else if (GrabGdiInitialSnapshot(g_dxgiPrevPixels, g_dxgiWidth, g_dxgiHeight)) {
                    g_needsRefinement = false;
                    return EncodeRefinementFrame(g_dxgiPrevPixels.data(), g_dxgiWidth, g_dxgiHeight, outBuffer, outX, outY, outWidth, outHeight);
                }
            }
            if (g_needsRefinement && !g_dxgiPrevPixels.empty()) {
                auto now = std::chrono::steady_clock::now();
                auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - g_lastMotionTime).count();
                if (elapsedMs >= 150) {
                    g_needsRefinement = false;
                    return EncodeRefinementFrame(g_dxgiPrevPixels.data(), g_dxgiWidth, g_dxgiHeight, outBuffer, outX, outY, outWidth, outHeight);
                }
            }
            return false;
        }

        if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_INVALID_CALL ||
            hr == DXGI_ERROR_ACCESS_DENIED || hr == DXGI_ERROR_SESSION_DISCONNECTED ||
            hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
            hr == (HRESULT)0x80070005L /* E_ACCESSDENIED */ || hr == (HRESULT)0x887A0026 || hr == (HRESULT)0x887A0027) {
            // Khi UAC xuất hiện, lock screen, Task Manager admin, hoặc thay đổi độ phân giải màn hình
            CleanupDxgi();
            g_lastDxgiRetryTime = std::chrono::steady_clock::now();
            InitGdi();
            return CaptureGdiFrame(outBuffer, outX, outY, outWidth, outHeight);
        }

        if (FAILED(hr) || !desktopResource) {
            return false;
        }

        RECT dirtyBounds = { g_dxgiWidth, g_dxgiHeight, 0, 0 };
        bool hasDirtyRects = false;
        bool hasMoveRects = false;
        if (frameInfo.TotalMetadataBufferSize > 0) {
            const size_t dirtyCapacity = (frameInfo.TotalMetadataBufferSize / sizeof(RECT)) + 1;
            std::vector<RECT> dirtyRects(dirtyCapacity);
            UINT rectCount = 0;
            if (SUCCEEDED(g_dxgiDupl->GetFrameDirtyRects(
                    static_cast<UINT>(dirtyRects.size() * sizeof(RECT)), dirtyRects.data(), &rectCount))) {
                const UINT maxRects = static_cast<UINT>(dirtyRects.size());
                for (UINT i = 0; i < rectCount && i < maxRects; ++i) {
                    dirtyBounds.left = (std::min)(dirtyBounds.left, dirtyRects[i].left);
                    dirtyBounds.top = (std::min)(dirtyBounds.top, dirtyRects[i].top);
                    dirtyBounds.right = (std::max)(dirtyBounds.right, dirtyRects[i].right);
                    dirtyBounds.bottom = (std::max)(dirtyBounds.bottom, dirtyRects[i].bottom);
                    hasDirtyRects = true;
                }
            }
            const size_t moveCapacity = (frameInfo.TotalMetadataBufferSize / sizeof(DXGI_OUTDUPL_MOVE_RECT)) + 1;
            std::vector<DXGI_OUTDUPL_MOVE_RECT> moveRects(moveCapacity);
            UINT moveCount = 0;
            if (SUCCEEDED(g_dxgiDupl->GetFrameMoveRects(
                    static_cast<UINT>(moveRects.size() * sizeof(DXGI_OUTDUPL_MOVE_RECT)), moveRects.data(), &moveCount))) {
                hasMoveRects = moveCount > 0;
            }
        }

        // Không có dirty/move metadata nghĩa là desktop không đổi trong frame này.
        // Bỏ qua sớm để tránh copy, quét và nén lại toàn màn hình.
        if (!hasDirtyRects && !hasMoveRects && !g_forceFullFrame.load(std::memory_order_acquire)) {
            g_dxgiDupl->ReleaseFrame();
            return false;
        }

        ID3D11Texture2D* desktopTexture = nullptr;
        hr = desktopResource->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&desktopTexture);
        desktopResource->Release();

        if (FAILED(hr) || !desktopTexture) {
            g_dxgiDupl->ReleaseFrame();
            return false;
        }

        // KIỂM TRA KÍCH THƯỚC VÀ ĐỊNH DẠNG AN TOÀN TRƯỚC KHI COPY (Chống crash khi UAC xuất hiện hoặc đổi resolution)
        D3D11_TEXTURE2D_DESC srcDesc = {};
        desktopTexture->GetDesc(&srcDesc);
        if (srcDesc.Width != (UINT)g_dxgiWidth || srcDesc.Height != (UINT)g_dxgiHeight || srcDesc.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
            desktopTexture->Release();
            g_dxgiDupl->ReleaseFrame();
            CleanupDxgi();
            g_lastDxgiRetryTime = std::chrono::steady_clock::now();
            return false;
        }

        // Copy từ VRAM sang Staging Texture (GPU copy cực nhanh < 0.5ms)
        g_d3dContext->CopyResource(g_stagingTexture, desktopTexture);
        desktopTexture->Release();
        g_dxgiDupl->ReleaseFrame();

        // Map bộ đệm sang CPU để nén
        D3D11_MAPPED_SUBRESOURCE mapped = {};
        hr = g_d3dContext->Map(g_stagingTexture, 0, D3D11_MAP_READ, 0, &mapped);
        if (FAILED(hr) || !mapped.pData) return false;

        int pixelsCount = g_dxgiWidth * g_dxgiHeight;
        int minX = g_dxgiWidth, minY = g_dxgiHeight, maxX = -1, maxY = -1;
        const uint32_t* curPixels = (const uint32_t*)mapped.pData;
        int rowPitchElements = mapped.RowPitch / sizeof(uint32_t);

        bool forceFull = g_forceFullFrame.exchange(false, std::memory_order_acq_rel);
        if (forceFull || hasMoveRects || g_dxgiPrevPixels.size() != (size_t)pixelsCount) {
            g_dxgiPrevPixels.clear();
            g_dxgiPrevPixels.resize(pixelsCount);
            for (int y = 0; y < g_dxgiHeight; ++y) {
                std::memcpy(&g_dxgiPrevPixels[y * g_dxgiWidth],
                            &curPixels[y * rowPitchElements],
                            g_dxgiWidth * sizeof(uint32_t));
            }
            minX = 0; minY = 0;
            maxX = g_dxgiWidth - 1; maxY = g_dxgiHeight - 1;
        } else {
            const int scanMinX = (std::max)(0L, (std::min)(static_cast<LONG>(g_dxgiWidth - 1), dirtyBounds.left));
            const int scanMinY = (std::max)(0L, (std::min)(static_cast<LONG>(g_dxgiHeight - 1), dirtyBounds.top));
            const int scanMaxX = (std::max)(scanMinX, (std::min)(g_dxgiWidth, static_cast<int>(dirtyBounds.right)));
            const int scanMaxY = (std::max)(scanMinY, (std::min)(g_dxgiHeight, static_cast<int>(dirtyBounds.bottom)));
            const size_t rowBytes = static_cast<size_t>(scanMaxX - scanMinX) * sizeof(uint32_t);
            for (int y = scanMinY; y < scanMaxY; ++y) {
                const int prevRowOffset = y * g_dxgiWidth;
                const int curRowOffset = y * rowPitchElements;
                const uint32_t* curRow = &curPixels[curRowOffset + scanMinX];
                uint32_t* prevRow = &g_dxgiPrevPixels[prevRowOffset + scanMinX];

                if (rowBytes > 0 && std::memcmp(curRow, prevRow, rowBytes) == 0) continue;

                if (y < minY) minY = y;
                if (y > maxY) maxY = y;
                for (int x = scanMinX; x < scanMaxX; ++x) {
                    if (curPixels[curRowOffset + x] != g_dxgiPrevPixels[prevRowOffset + x]) {
                        if (x < minX) minX = x;
                        break;
                    }
                }
                for (int x = scanMaxX - 1; x >= scanMinX; --x) {
                    if (curPixels[curRowOffset + x] != g_dxgiPrevPixels[prevRowOffset + x]) {
                        if (x > maxX) maxX = x;
                        break;
                    }
                }
                if (rowBytes > 0) std::memcpy(prevRow, curRow, rowBytes);
            }
        }

        if (minX > maxX || minY > maxY) {
            g_d3dContext->Unmap(g_stagingTexture, 0);
            if (g_needsRefinement && !g_dxgiPrevPixels.empty()) {
                auto now = std::chrono::steady_clock::now();
                auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - g_lastMotionTime).count();
                if (elapsedMs >= 150) {
                    g_needsRefinement = false;
                    return EncodeRefinementFrame(g_dxgiPrevPixels.data(), g_dxgiWidth, g_dxgiHeight, outBuffer, outX, outY, outWidth, outHeight);
                }
            }
            return false;
        }

        // Màn hình có chuyển động: Đánh dấu cần làm nét (Progressive Refinement) khi dừng
        g_needsRefinement = true;
        g_lastMotionTime = std::chrono::steady_clock::now();

        int alignedX = minX & ~1;
        int alignedY = minY & ~1;
        int alignedW = maxX - alignedX + 1;
        int alignedH = maxY - alignedY + 1;
        if ((alignedW & 1) && (alignedX + alignedW < g_dxgiWidth)) alignedW++;
        if ((alignedH & 1) && (alignedY + alignedH < g_dxgiHeight)) alignedH++;

        outX = alignedX;
        outY = alignedY;
        outWidth = alignedW;
        outHeight = alignedH;

        const unsigned char* cropStartPtr = ((const unsigned char*)mapped.pData) + (outY * mapped.RowPitch) + (outX * 4);

        int changedArea = outWidth * outHeight;
        CompressionConfig cfg = GetCompressionConfig(changedArea, pixelsCount);

        int compressRes = tjCompress2(
            g_tjCompressor,
            cropStartPtr,
            outWidth,
            mapped.RowPitch,
            outHeight,
            TJPF_BGRX,
            &g_jpegBuf,
            &g_jpegBufSize,
            cfg.subsamp,
            cfg.quality,
            TJFLAG_FASTDCT | TJFLAG_FASTUPSAMPLE
        );

        g_d3dContext->Unmap(g_stagingTexture, 0);

        if (compressRes != 0 || !g_jpegBuf || g_jpegBufSize == 0) {
            return false;
        }

        Protocol::VideoDeltaHeader delta = { outX, outY, outWidth, outHeight };
        outBuffer.resize(sizeof(delta) + g_jpegBufSize);
        std::memcpy(outBuffer.data(), &delta, sizeof(delta));
        std::memcpy(outBuffer.data() + sizeof(delta), g_jpegBuf, g_jpegBufSize);

        return true;
    }

    // ==========================================
    // 2. GDI BITBLT FALLBACK ENGINE (CPU)
    // ==========================================
    int g_gdiWidth = 0;
    int g_gdiHeight = 0;
    HDC g_hDesktopDC = NULL;
    HDC g_hCaptureDC = NULL;
    HBITMAP g_hDibBitmap = NULL;
    HBITMAP g_hOldBitmap = NULL;
    uint32_t* g_dibPixels = nullptr;
    std::vector<uint32_t> g_gdiPrevPixels;

    void CleanupGdi() {
        g_gdiPrevPixels.clear();
        if (g_hCaptureDC && g_hOldBitmap) SelectObject(g_hCaptureDC, g_hOldBitmap);
        if (g_hDibBitmap) DeleteObject(g_hDibBitmap);
        if (g_hCaptureDC) DeleteDC(g_hCaptureDC);
        if (g_hDesktopDC) ReleaseDC(NULL, g_hDesktopDC);

        g_hCaptureDC = NULL;
        g_hDesktopDC = NULL;
        g_hDibBitmap = NULL;
        g_hOldBitmap = NULL;
        g_dibPixels = nullptr;
    }

    bool InitGdi() {
        int curW = GetSystemMetrics(SM_CXSCREEN);
        int curH = GetSystemMetrics(SM_CYSCREEN);
        if (g_hCaptureDC && g_hDibBitmap && g_dibPixels && g_gdiWidth == curW && g_gdiHeight == curH) {
            return true;
        }
        CleanupGdi();

        HDESK hInputDesk = OpenInputDesktop(0, FALSE, GENERIC_ALL);
        if (!hInputDesk) hInputDesk = OpenDesktopA("Default", 0, FALSE, GENERIC_ALL);
        if (hInputDesk) {
            SetThreadDesktop(hInputDesk);
            CloseDesktop(hInputDesk);
        }

        g_gdiWidth = GetSystemMetrics(SM_CXSCREEN);
        g_gdiHeight = GetSystemMetrics(SM_CYSCREEN);

        g_hDesktopDC = GetDC(NULL);
        if (!g_hDesktopDC) return false;

        g_hCaptureDC = CreateCompatibleDC(g_hDesktopDC);
        if (!g_hCaptureDC) {
            ReleaseDC(NULL, g_hDesktopDC);
            g_hDesktopDC = NULL;
            return false;
        }

        BITMAPINFO bmi = {0};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = g_gdiWidth;
        bmi.bmiHeader.biHeight = -g_gdiHeight;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        g_hDibBitmap = CreateDIBSection(g_hCaptureDC, &bmi, DIB_RGB_COLORS, (void**)&g_dibPixels, NULL, 0);
        if (!g_hDibBitmap || !g_dibPixels) {
            CleanupGdi();
            return false;
        }

        g_hOldBitmap = (HBITMAP)SelectObject(g_hCaptureDC, g_hDibBitmap);
        g_gdiPrevPixels.clear();
        return true;
    }

    bool CaptureGdiFrame(std::vector<char>& outBuffer, int& outX, int& outY, int& outWidth, int& outHeight) {
        HDC hScreenDC = GetDC(NULL);
        if (!hScreenDC) return false;

        BOOL bltOk = BitBlt(g_hCaptureDC, 0, 0, g_gdiWidth, g_gdiHeight, hScreenDC, 0, 0, SRCCOPY);
        ReleaseDC(NULL, hScreenDC);

        if (!bltOk) {
            return false;
        }

        int pixelsCount = g_gdiWidth * g_gdiHeight;
        int minX = g_gdiWidth, minY = g_gdiHeight, maxX = -1, maxY = -1;

        bool forceFull = g_forceFullFrame.exchange(false, std::memory_order_acq_rel);
        if (forceFull || g_gdiPrevPixels.empty()) {
            g_gdiPrevPixels.assign(g_dibPixels, g_dibPixels + pixelsCount);
            minX = 0; minY = 0;
            maxX = g_gdiWidth - 1; maxY = g_gdiHeight - 1;
        } else {
            const size_t rowBytes = g_gdiWidth * sizeof(uint32_t);
            for (int y = 0; y < g_gdiHeight; ++y) {
                int rowOffset = y * g_gdiWidth;
                if (std::memcmp(&g_dibPixels[rowOffset], &g_gdiPrevPixels[rowOffset], rowBytes) == 0) {
                    continue;
                }

                if (y < minY) minY = y;
                if (y > maxY) maxY = y;

                for (int x = 0; x < g_gdiWidth; ++x) {
                    if (g_dibPixels[rowOffset + x] != g_gdiPrevPixels[rowOffset + x]) {
                        if (x < minX) minX = x;
                        break;
                    }
                }
                for (int x = g_gdiWidth - 1; x >= minX; --x) {
                    if (g_dibPixels[rowOffset + x] != g_gdiPrevPixels[rowOffset + x]) {
                        if (x > maxX) maxX = x;
                        break;
                    }
                }
                std::memcpy(&g_gdiPrevPixels[rowOffset], &g_dibPixels[rowOffset], rowBytes);
            }
        }

        if (minX > maxX || minY > maxY) {
            if (g_needsRefinement && !g_gdiPrevPixels.empty()) {
                auto now = std::chrono::steady_clock::now();
                auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - g_lastMotionTime).count();
                if (elapsedMs >= 150) {
                    g_needsRefinement = false;
                    return EncodeRefinementFrame(g_gdiPrevPixels.data(), g_gdiWidth, g_gdiHeight, outBuffer, outX, outY, outWidth, outHeight);
                }
            }
            return false;
        }

        // Màn hình có chuyển động: Đánh dấu cần làm nét (Progressive Refinement) khi dừng
        g_needsRefinement = true;
        g_lastMotionTime = std::chrono::steady_clock::now();

        int alignedX = minX & ~1;
        int alignedY = minY & ~1;
        int alignedW = maxX - alignedX + 1;
        int alignedH = maxY - alignedY + 1;
        if ((alignedW & 1) && (alignedX + alignedW < g_gdiWidth)) alignedW++;
        if ((alignedH & 1) && (alignedY + alignedH < g_gdiHeight)) alignedH++;

        outX = alignedX;
        outY = alignedY;
        outWidth = alignedW;
        outHeight = alignedH;

        const unsigned char* cropStartPtr = (const unsigned char*)(g_dibPixels + (outY * g_gdiWidth) + outX);
        int pitch = g_gdiWidth * 4;

        int changedArea = outWidth * outHeight;
        CompressionConfig cfg = GetCompressionConfig(changedArea, pixelsCount);

        if (tjCompress2(g_tjCompressor, cropStartPtr, outWidth, pitch, outHeight,
                        TJPF_BGRX, &g_jpegBuf, &g_jpegBufSize,
                        cfg.subsamp, cfg.quality, TJFLAG_FASTDCT | TJFLAG_FASTUPSAMPLE) != 0) {
            return false;
        }

        if (g_jpegBuf && g_jpegBufSize > 0) {
            Protocol::VideoDeltaHeader delta = { outX, outY, outWidth, outHeight };
            outBuffer.resize(sizeof(delta) + g_jpegBufSize);
            std::memcpy(outBuffer.data(), &delta, sizeof(delta));
            std::memcpy(outBuffer.data() + sizeof(delta), g_jpegBuf, g_jpegBufSize);
            return true;
        }

        return false;
    }
}

namespace ScreenCapture {

    bool Initialize() {
        if (g_isInitialized) return true;

        Diagnostics::LogEvent("capture_init", "begin");
        g_needsRefinement = false;
        g_lastMotionTime = std::chrono::steady_clock::now();

        g_tjCompressor = tjInitCompress();
        if (!g_tjCompressor) {
            Diagnostics::LogEvent("capture_init_failed", "TurboJPEG compressor initialization failed");
            return false;
        }

        // Ưu tiên khởi tạo DirectX 11 Desktop Duplication API (GPU)
        if (InitDxgi()) {
            g_useDxgi = true;
            std::cout << "[ScreenCapture] Active Engine: DirectX 11 Desktop Duplication (GPU Accelerated, 0% CPU Idle)\n";
            Diagnostics::SetCaptureEngine("DXGI");
            Diagnostics::LogEvent("capture_engine", "DXGI Desktop Duplication selected");
        } else {
            // Tự động chuyển về GDI BitBlt nếu card màn hình hoặc môi trường không hỗ trợ DXGI
            g_useDxgi = false;
            if (!InitGdi()) {
                tjDestroy(g_tjCompressor);
                g_tjCompressor = nullptr;
                Diagnostics::LogEvent("capture_init_failed", "DXGI and GDI initialization both failed");
                return false;
            }
            std::cout << "[ScreenCapture] Active Engine: GDI BitBlt Fallback Engine\n";
            Diagnostics::SetCaptureEngine("GDI");
            Diagnostics::LogEvent("capture_engine", "DXGI initialization failed; GDI fallback selected");
        }

        g_isInitialized = true;
        Diagnostics::LogEvent("capture_init", "success");
        return true;
    }

    bool CaptureFrame(std::vector<char>& outBuffer, int& outX, int& outY, int& outWidth, int& outHeight) {
        if (!g_isInitialized) return false;

        if (g_useDxgi) {
            bool ok = CaptureDxgiFrame(outBuffer, outX, outY, outWidth, outHeight);
            if (!ok && !g_dxgiDupl) {
                return CaptureGdiFrame(outBuffer, outX, outY, outWidth, outHeight);
            }
            return ok;
        } else {
            return CaptureGdiFrame(outBuffer, outX, outY, outWidth, outHeight);
        }
    }

    void ReportSendTime(double sendTimeMs) {
        // Dự trữ nếu sau này cần phân tích độ trễ
    }

    void ForceFullFrame() {
        g_forceFullFrame.store(true, std::memory_order_release);
    }

    void Cleanup() {
        if (!g_isInitialized) return;

        g_needsRefinement = false;

        CleanupDxgi();
        CleanupGdi();

        if (g_jpegBuf) {
            tjFree(g_jpegBuf);
            g_jpegBuf = nullptr;
            g_jpegBufSize = 0;
        }

        if (g_tjCompressor) {
            tjDestroy(g_tjCompressor);
            g_tjCompressor = nullptr;
        }

        g_isInitialized = false;
    }

    void SetVideoConfig(uint8_t /*qualityPreset*/, uint8_t /*targetFps*/) {
        // Giữ chất lượng BALANCED (65), chạy mục tiêu 60 FPS để kiểm thử tải cao.
        g_qualityPreset.store(Protocol::QUALITY_BALANCED, std::memory_order_release);
        g_targetFps.store(60, std::memory_order_release);
    }

    uint8_t GetQualityPreset() {
        return Protocol::QUALITY_BALANCED;
    }

    uint8_t GetTargetFps() {
        return 60;
    }

    const uint32_t* GetCurrentFramePixels(int& outWidth, int& outHeight) {
        if (g_useDxgi && !g_dxgiPrevPixels.empty()) {
            outWidth = g_dxgiWidth;
            outHeight = g_dxgiHeight;
            return g_dxgiPrevPixels.data();
        } else if (!g_gdiPrevPixels.empty()) {
            outWidth = g_gdiWidth;
            outHeight = g_gdiHeight;
            return g_gdiPrevPixels.data();
        } else if (g_dibPixels) {
            outWidth = g_gdiWidth;
            outHeight = g_gdiHeight;
            return g_dibPixels;
        } else {
            // Snapshot fallback nếu chưa có khung hình nào trong bộ nhớ
            outWidth = GetSystemMetrics(SM_CXSCREEN);
            outHeight = GetSystemMetrics(SM_CYSCREEN);
            if (outWidth > 0 && outHeight > 0) {
                if (GrabGdiInitialSnapshot(g_dxgiPrevPixels, outWidth, outHeight)) {
                    g_dxgiWidth = outWidth;
                    g_dxgiHeight = outHeight;
                    return g_dxgiPrevPixels.data();
                }
            }
        }
        outWidth = 0;
        outHeight = 0;
        return nullptr;
    }
}
