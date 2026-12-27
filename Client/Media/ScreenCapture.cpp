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
    std::atomic<bool> g_forceFullFrame(false);
    bool g_needsRefinement = false;
    RECT g_refineBounds = { 0, 0, 0, 0 };
    std::chrono::steady_clock::time_point g_lastMotionTime = std::chrono::steady_clock::now();

    struct CompressionConfig {
        int quality;
        int subsamp;
    };

    // Mức nén chuẩn cân bằng tối ưu theo tỷ lệ vùng thay đổi (TJSAMP_420)
    // Giữ hình ảnh và văn bản rõ nét, đồng thời tiết kiệm băng thông mạng
    CompressionConfig GetCompressionConfig(int changedArea, int totalPixels) {
        const double changeRatio = (totalPixels > 0)
            ? static_cast<double>(changedArea) / static_cast<double>(totalPixels)
            : 1.0;
        // Khi vùng thay đổi lớn (cuộn trang/toàn màn hình), tạm hạ JPEG xuống Q28 để giữ mượt,
        // sau đó Progressive Refinement sẽ tự làm nét lại Q70 khi dừng chuyển động 150ms.
        if (changeRatio >= 0.45) return { 28, TJSAMP_420 };
        if (changeRatio >= 0.25) return { 45, TJSAMP_420 };
        if (changeRatio >= 0.10) return { 55, TJSAMP_420 };
        return { 65, TJSAMP_420 };
    }

    // Nén vùng màn hình cần tinh chỉnh (Progressive Refinement) khi người dùng dừng chuyển động
    // Chỉ kích hoạt sau 150ms đứng yên nếu frame trước bị nén ở quality < 65
    bool EncodeRefinementRect(const uint32_t* pixels, int frameWidth, int frameHeight,
                              int rx, int ry, int rw, int rh,
                              std::vector<char>& outBuffer,
                              int& outX, int& outY, int& outWidth, int& outHeight) {
        if (!pixels || frameWidth <= 0 || frameHeight <= 0 || !g_tjCompressor) return false;

        rx = (std::max)(0, rx);
        ry = (std::max)(0, ry);
        int rRight = (std::min)(frameWidth, rx + rw);
        int rBottom = (std::min)(frameHeight, ry + rh);
        rw = rRight - rx;
        rh = rBottom - ry;
        if (rw <= 0 || rh <= 0) return false;

        outX = rx;
        outY = ry;
        outWidth = rw;
        outHeight = rh;

        const unsigned char* cropPtr =
            reinterpret_cast<const unsigned char*>(pixels + (static_cast<size_t>(ry) * frameWidth + rx));
        int compressRes = tjCompress2(
            g_tjCompressor,
            cropPtr,
            rw,
            frameWidth * static_cast<int>(sizeof(uint32_t)),
            rh,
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

        Protocol::VideoDeltaHeader delta = { rx, ry, rw, rh };
        outBuffer.resize(sizeof(delta) + g_jpegBufSize);
        std::memcpy(outBuffer.data(), &delta, sizeof(delta));
        std::memcpy(outBuffer.data() + sizeof(delta), g_jpegBuf, g_jpegBufSize);
        return true;
    }

    void RecordRefinementArea(int x, int y, int w, int h, int quality) {
        if (quality >= 65 || w <= 0 || h <= 0) return;

        if (!g_needsRefinement) {
            g_refineBounds = { x, y, x + w, y + h };
            g_needsRefinement = true;
        } else {
            g_refineBounds.left = (std::min)(g_refineBounds.left, static_cast<LONG>(x));
            g_refineBounds.top = (std::min)(g_refineBounds.top, static_cast<LONG>(y));
            g_refineBounds.right = (std::max)(g_refineBounds.right, static_cast<LONG>(x + w));
            g_refineBounds.bottom = (std::max)(g_refineBounds.bottom, static_cast<LONG>(y + h));
        }
        g_lastMotionTime = std::chrono::steady_clock::now();
    }

    bool TryEncodePendingRefinement(const uint32_t* pixels, int width, int height,
                                    std::vector<char>& outBuffer,
                                    int& outX, int& outY, int& outWidth, int& outHeight) {
        if (!g_needsRefinement || !pixels || width <= 0 || height <= 0) return false;
        auto now = std::chrono::steady_clock::now();
        auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - g_lastMotionTime).count();
        if (elapsedMs < 150) return false;

        g_needsRefinement = false;
        RECT bounds = g_refineBounds;
        g_refineBounds = { 0, 0, 0, 0 };
        return EncodeRefinementRect(
            pixels, width, height,
            bounds.left, bounds.top,
            bounds.right - bounds.left, bounds.bottom - bounds.top,
            outBuffer, outX, outY, outWidth, outHeight
        );
    }

    // Forward declarations for fallback engine
    bool InitGdi();
    void CleanupGdi();
    bool CaptureGdiFrame(std::vector<char>& outBuffer, int& outX, int& outY, int& outWidth, int& outHeight, bool encodeJpeg);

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
    std::vector<uint32_t> g_dxgiCurPixels;
    std::vector<RECT> g_dirtyRectsScratch;
    std::vector<DXGI_OUTDUPL_MOVE_RECT> g_moveRectsScratch;
    std::chrono::steady_clock::time_point g_lastDxgiRetryTime = std::chrono::steady_clock::now();
    int g_dxgiRetryFailures = 0;
    constexpr int MAX_DXGI_RETRIES = 3;
    constexpr int DXGI_RETRY_INTERVAL_MS = 5000;

    HDESK g_savedThreadDesktop = nullptr;
    HDESK g_ownedInputDesktop = nullptr;

    void RestoreThreadDesktopIfAttached() {
        if (g_ownedInputDesktop) {
            if (g_savedThreadDesktop) {
                SetThreadDesktop(g_savedThreadDesktop);
            }
            CloseDesktop(g_ownedInputDesktop);
            g_ownedInputDesktop = nullptr;
            g_savedThreadDesktop = nullptr;
        }
    }

    void EnsureThreadOnInputDesktop() {
        RestoreThreadDesktopIfAttached();

        HDESK hCurDesk = GetThreadDesktop(GetCurrentThreadId()); // Không CloseDesktop handle trả về từ GetThreadDesktop
        HDESK hInputDesk = OpenInputDesktop(0, FALSE, GENERIC_READ);
        if (!hInputDesk) return;

        wchar_t curName[256] = {};
        wchar_t inName[256] = {};
        DWORD lenCur = 0, lenIn = 0;
        bool okCur = hCurDesk && GetUserObjectInformationW(hCurDesk, UOI_NAME, curName, sizeof(curName), &lenCur);
        bool okIn = GetUserObjectInformationW(hInputDesk, UOI_NAME, inName, sizeof(inName), &lenIn);
        if (okCur && okIn && _wcsicmp(curName, inName) == 0) {
            CloseDesktop(hInputDesk);
            return;
        }

        if (SetThreadDesktop(hInputDesk)) {
            g_savedThreadDesktop = hCurDesk;
            g_ownedInputDesktop = hInputDesk;
        } else {
            CloseDesktop(hInputDesk);
        }
    }

    void CleanupDxgi(bool destroyDevice = false) {
        g_dxgiPrevPixels.clear();
        g_dxgiCurPixels.clear();
        g_dirtyRectsScratch.clear();
        g_moveRectsScratch.clear();
        if (g_stagingTexture) { g_stagingTexture->Release(); g_stagingTexture = nullptr; }
        if (g_dxgiDupl) { g_dxgiDupl->Release(); g_dxgiDupl = nullptr; }
        if (g_d3dContext) {
            g_d3dContext->ClearState();
            g_d3dContext->Flush();
        }
        if (destroyDevice) {
            if (g_d3dContext) { g_d3dContext->Release(); g_d3dContext = nullptr; }
            if (g_d3dDevice) { g_d3dDevice->Release(); g_d3dDevice = nullptr; }
        }
    }

    bool EnsureD3D11Device() {
        if (g_d3dDevice && g_d3dContext) {
            if (g_d3dDevice->GetDeviceRemovedReason() == S_OK) {
                return true;
            }
            CleanupDxgi(true);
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
            if (FAILED(hr)) {
                g_d3dDevice = nullptr;
                g_d3dContext = nullptr;
                return false;
            }
        }
        return true;
    }

    bool InitDxgi() {
        CleanupDxgi(false);

        // Gán thread vào Input Desktop hiện tại an toàn (tránh rò rỉ Desktop handle do CloseDesktop ERROR_BUSY)
        EnsureThreadOnInputDesktop();

        // Tái sử dụng D3D11 Device xuyên suốt vòng đời ứng dụng (tránh rò rỉ Thread handle trong driver GPU)
        if (!EnsureD3D11Device()) return false;

        // 2. Lấy DXGI Output 1 (Màn hình chính)
        IDXGIDevice* dxgiDevice = nullptr;
        HRESULT hr = g_d3dDevice->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDevice);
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
            bool deviceLost = (g_d3dDevice && g_d3dDevice->GetDeviceRemovedReason() != S_OK);
            CleanupDxgi(deviceLost);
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

    bool CaptureDxgiFrame(std::vector<char>& outBuffer, int& outX, int& outY, int& outWidth, int& outHeight, bool encodeJpeg) {
        if (!g_dxgiDupl || !g_stagingTexture || !g_tjCompressor) {
            // Chỉ thử tái khởi tạo DXGI tối đa 3 lần (mỗi lần cách 5 giây) để tránh spam tạo/hủy D3D11Device gây giật khựng
            if (g_dxgiRetryFailures < MAX_DXGI_RETRIES) {
                auto now = std::chrono::steady_clock::now();
                if (std::chrono::duration_cast<std::chrono::milliseconds>(now - g_lastDxgiRetryTime).count() >= DXGI_RETRY_INTERVAL_MS) {
                    g_lastDxgiRetryTime = now;
                    if (InitDxgi()) {
                        g_dxgiRetryFailures = 0;
                    } else {
                        ++g_dxgiRetryFailures;
                        if (g_dxgiRetryFailures >= MAX_DXGI_RETRIES) {
                            g_useDxgi = false;
                            Diagnostics::SetCaptureEngine("GDI");
                            Diagnostics::LogEvent("capture_engine", "DXGI retry limit reached; staying on GDI fallback");
                        }
                        InitGdi();
                        return CaptureGdiFrame(outBuffer, outX, outY, outWidth, outHeight, encodeJpeg);
                    }
                } else {
                    InitGdi();
                    return CaptureGdiFrame(outBuffer, outX, outY, outWidth, outHeight, encodeJpeg);
                }
            } else {
                InitGdi();
                return CaptureGdiFrame(outBuffer, outX, outY, outWidth, outHeight, encodeJpeg);
            }
        }

        DXGI_OUTDUPL_FRAME_INFO frameInfo = {};
        IDXGIResource* desktopResource = nullptr;

        // Timeout 16ms: Phản hồi nhanh cho DWM và đảm bảo nhịp tinh chỉnh 150ms trong ngân sách 30 FPS
        HRESULT hr = g_dxgiDupl->AcquireNextFrame(16, &frameInfo, &desktopResource);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
            // Khi vừa kết nối hoặc màn hình tĩnh tuyệt đối, chủ động chụp 1 frame ban đầu để Manager không bị trắng màn hình
            if (g_dxgiPrevPixels.empty()) {
                g_forceFullFrame.store(false, std::memory_order_relaxed);
                if (GrabGdiInitialSnapshot(g_dxgiPrevPixels, g_dxgiWidth, g_dxgiHeight)) {
                    g_needsRefinement = false;
                    g_refineBounds = { 0, 0, 0, 0 };
                    return EncodeRefinementRect(g_dxgiPrevPixels.data(), g_dxgiWidth, g_dxgiHeight,
                                                0, 0, g_dxgiWidth, g_dxgiHeight,
                                                outBuffer, outX, outY, outWidth, outHeight);
                }
            }
            if (g_forceFullFrame.exchange(false, std::memory_order_acq_rel)) {
                if (!g_dxgiPrevPixels.empty()) {
                    g_needsRefinement = false;
                    g_refineBounds = { 0, 0, 0, 0 };
                    return EncodeRefinementRect(g_dxgiPrevPixels.data(), g_dxgiWidth, g_dxgiHeight,
                                                0, 0, g_dxgiWidth, g_dxgiHeight,
                                                outBuffer, outX, outY, outWidth, outHeight);
                } else if (GrabGdiInitialSnapshot(g_dxgiPrevPixels, g_dxgiWidth, g_dxgiHeight)) {
                    g_needsRefinement = false;
                    g_refineBounds = { 0, 0, 0, 0 };
                    return EncodeRefinementRect(g_dxgiPrevPixels.data(), g_dxgiWidth, g_dxgiHeight,
                                                0, 0, g_dxgiWidth, g_dxgiHeight,
                                                outBuffer, outX, outY, outWidth, outHeight);
                }
            }
            if (!encodeJpeg) return false;
            return TryEncodePendingRefinement(
                g_dxgiPrevPixels.data(), g_dxgiWidth, g_dxgiHeight,
                outBuffer, outX, outY, outWidth, outHeight
            );
        }

        if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_INVALID_CALL ||
            hr == DXGI_ERROR_ACCESS_DENIED || hr == DXGI_ERROR_SESSION_DISCONNECTED ||
            hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
            hr == (HRESULT)0x80070005L /* E_ACCESSDENIED */ || hr == (HRESULT)0x887A0026 || hr == (HRESULT)0x887A0027) {
            // Khi UAC xuất hiện, lock screen, Task Manager admin, hoặc thay đổi độ phân giải màn hình
            bool deviceLost = (hr == DXGI_ERROR_DEVICE_REMOVED ||
                               hr == DXGI_ERROR_DEVICE_RESET ||
                               (g_d3dDevice && g_d3dDevice->GetDeviceRemovedReason() != S_OK));
            CleanupDxgi(deviceLost);
            g_lastDxgiRetryTime = std::chrono::steady_clock::now();
            InitGdi();
            return CaptureGdiFrame(outBuffer, outX, outY, outWidth, outHeight, encodeJpeg);
        }

        if (FAILED(hr) || !desktopResource) {
            return false;
        }

        RECT dirtyBounds = { g_dxgiWidth, g_dxgiHeight, 0, 0 };
        bool hasDirtyRects = false;
        bool hasMoveRects = false;
        if (frameInfo.TotalMetadataBufferSize > 0) {
            const size_t dirtyCapacity = (frameInfo.TotalMetadataBufferSize / sizeof(RECT)) + 1;
            if (g_dirtyRectsScratch.size() < dirtyCapacity) {
                g_dirtyRectsScratch.resize(dirtyCapacity);
            }
            UINT dirtyBytes = 0;
            if (SUCCEEDED(g_dxgiDupl->GetFrameDirtyRects(
                    static_cast<UINT>(g_dirtyRectsScratch.size() * sizeof(RECT)),
                    g_dirtyRectsScratch.data(), &dirtyBytes))) {
                const UINT rectCount = dirtyBytes / static_cast<UINT>(sizeof(RECT));
                const UINT maxRects = static_cast<UINT>(g_dirtyRectsScratch.size());
                for (UINT i = 0; i < rectCount && i < maxRects; ++i) {
                    dirtyBounds.left = (std::min)(dirtyBounds.left, g_dirtyRectsScratch[i].left);
                    dirtyBounds.top = (std::min)(dirtyBounds.top, g_dirtyRectsScratch[i].top);
                    dirtyBounds.right = (std::max)(dirtyBounds.right, g_dirtyRectsScratch[i].right);
                    dirtyBounds.bottom = (std::max)(dirtyBounds.bottom, g_dirtyRectsScratch[i].bottom);
                    hasDirtyRects = true;
                }
            }
            const size_t moveCapacity = (frameInfo.TotalMetadataBufferSize / sizeof(DXGI_OUTDUPL_MOVE_RECT)) + 1;
            if (g_moveRectsScratch.size() < moveCapacity) {
                g_moveRectsScratch.resize(moveCapacity);
            }
            UINT moveBytes = 0;
            if (SUCCEEDED(g_dxgiDupl->GetFrameMoveRects(
                    static_cast<UINT>(g_moveRectsScratch.size() * sizeof(DXGI_OUTDUPL_MOVE_RECT)),
                    g_moveRectsScratch.data(), &moveBytes))) {
                const UINT moveCount = moveBytes / static_cast<UINT>(sizeof(DXGI_OUTDUPL_MOVE_RECT));
                const UINT maxMoves = static_cast<UINT>(g_moveRectsScratch.size());
                for (UINT i = 0; i < moveCount && i < maxMoves; ++i) {
                    const DXGI_OUTDUPL_MOVE_RECT& mr = g_moveRectsScratch[i];
                    const LONG mw = mr.DestinationRect.right - mr.DestinationRect.left;
                    const LONG mh = mr.DestinationRect.bottom - mr.DestinationRect.top;
                    if (mw > 0 && mh > 0) {
                        dirtyBounds.left = (std::min)(dirtyBounds.left, (std::min)(mr.DestinationRect.left, mr.SourcePoint.x));
                        dirtyBounds.top = (std::min)(dirtyBounds.top, (std::min)(mr.DestinationRect.top, mr.SourcePoint.y));
                        dirtyBounds.right = (std::max)(dirtyBounds.right, (std::max)(mr.DestinationRect.right, mr.SourcePoint.x + mw));
                        dirtyBounds.bottom = (std::max)(dirtyBounds.bottom, (std::max)(mr.DestinationRect.bottom, mr.SourcePoint.y + mh));
                        hasMoveRects = true;
                    }
                }
            }
        }

        // Không có dirty/move metadata nghĩa là desktop không đổi trong frame này.
        // Bỏ qua sớm để tránh copy, quét và nén lại toàn màn hình.
        if (!hasDirtyRects && !hasMoveRects && !g_forceFullFrame.load(std::memory_order_acquire)) {
            desktopResource->Release();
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

        const int pixelsCount = g_dxgiWidth * g_dxgiHeight;
        bool forceFull = g_forceFullFrame.exchange(false, std::memory_order_acq_rel);
        bool needFullCopy = forceFull || (g_dxgiPrevPixels.size() != static_cast<size_t>(pixelsCount)) ||
                            (!hasDirtyRects && !hasMoveRects);

        int copyMinX = 0, copyMinY = 0, copyMaxX = g_dxgiWidth, copyMaxY = g_dxgiHeight;
        if (!needFullCopy) {
            copyMinX = (std::max)(0, static_cast<int>(dirtyBounds.left));
            copyMinY = (std::max)(0, static_cast<int>(dirtyBounds.top));
            copyMaxX = (std::min)(g_dxgiWidth, static_cast<int>(dirtyBounds.right));
            copyMaxY = (std::min)(g_dxgiHeight, static_cast<int>(dirtyBounds.bottom));
            if (copyMinX >= copyMaxX || copyMinY >= copyMaxY) {
                desktopTexture->Release();
                g_dxgiDupl->ReleaseFrame();
                return false;
            }
        }

        // Copy từ VRAM sang Staging Texture: chỉ copy vùng dirty/move bằng CopySubresourceRegion khi có thể
        if (needFullCopy || (copyMinX == 0 && copyMinY == 0 && copyMaxX == g_dxgiWidth && copyMaxY == g_dxgiHeight)) {
            g_d3dContext->CopyResource(g_stagingTexture, desktopTexture);
            copyMinX = 0; copyMinY = 0; copyMaxX = g_dxgiWidth; copyMaxY = g_dxgiHeight;
        } else {
            D3D11_BOX copyBox = {};
            copyBox.left = static_cast<UINT>(copyMinX);
            copyBox.top = static_cast<UINT>(copyMinY);
            copyBox.front = 0;
            copyBox.right = static_cast<UINT>(copyMaxX);
            copyBox.bottom = static_cast<UINT>(copyMaxY);
            copyBox.back = 1;
            g_d3dContext->CopySubresourceRegion(
                g_stagingTexture, 0,
                static_cast<UINT>(copyMinX), static_cast<UINT>(copyMinY), 0,
                desktopTexture, 0, &copyBox
            );
        }
        desktopTexture->Release();
        g_dxgiDupl->ReleaseFrame();

        // Map staging -> copy tuần tự 1 lần sang CPU RAM (g_dxgiCurPixels) rồi Unmap ngay
        D3D11_MAPPED_SUBRESOURCE mapped = {};
        hr = g_d3dContext->Map(g_stagingTexture, 0, D3D11_MAP_READ, 0, &mapped);
        if (FAILED(hr) || !mapped.pData) return false;

        if (g_dxgiCurPixels.size() != static_cast<size_t>(pixelsCount)) {
            g_dxgiCurPixels.resize(pixelsCount);
        }
        const uint32_t* mappedPixels = reinterpret_cast<const uint32_t*>(mapped.pData);
        const int rowPitchElements = static_cast<int>(mapped.RowPitch / sizeof(uint32_t));
        const size_t copyRowBytes = static_cast<size_t>(copyMaxX - copyMinX) * sizeof(uint32_t);
        for (int y = copyMinY; y < copyMaxY; ++y) {
            std::memcpy(
                &g_dxgiCurPixels[static_cast<size_t>(y) * g_dxgiWidth + copyMinX],
                &mappedPixels[static_cast<size_t>(y) * rowPitchElements + copyMinX],
                copyRowBytes
            );
        }
        g_d3dContext->Unmap(g_stagingTexture, 0);

        int minX = g_dxgiWidth, minY = g_dxgiHeight, maxX = -1, maxY = -1;

        if (needFullCopy) {
            if (g_dxgiPrevPixels.size() != static_cast<size_t>(pixelsCount)) {
                g_dxgiPrevPixels.resize(pixelsCount);
            }
            std::memcpy(g_dxgiPrevPixels.data(), g_dxgiCurPixels.data(), static_cast<size_t>(pixelsCount) * sizeof(uint32_t));
            minX = 0; minY = 0;
            maxX = g_dxgiWidth - 1; maxY = g_dxgiHeight - 1;
        } else {
            const size_t rowBytes = copyRowBytes;
            for (int y = copyMinY; y < copyMaxY; ++y) {
                const size_t rowOffset = static_cast<size_t>(y) * g_dxgiWidth;
                const uint32_t* curRow = &g_dxgiCurPixels[rowOffset + copyMinX];
                uint32_t* prevRow = &g_dxgiPrevPixels[rowOffset + copyMinX];

                if (rowBytes > 0 && std::memcmp(curRow, prevRow, rowBytes) == 0) continue;

                if (y < minY) minY = y;
                if (y > maxY) maxY = y;
                for (int x = copyMinX; x < copyMaxX; ++x) {
                    if (g_dxgiCurPixels[rowOffset + x] != g_dxgiPrevPixels[rowOffset + x]) {
                        if (x < minX) minX = x;
                        break;
                    }
                }
                for (int x = copyMaxX - 1; x >= copyMinX; --x) {
                    if (g_dxgiCurPixels[rowOffset + x] != g_dxgiPrevPixels[rowOffset + x]) {
                        if (x > maxX) maxX = x;
                        break;
                    }
                }
                if (rowBytes > 0) std::memcpy(prevRow, curRow, rowBytes);
            }
        }

        if (minX > maxX || minY > maxY) {
            if (!encodeJpeg) return false;
            return TryEncodePendingRefinement(
                g_dxgiPrevPixels.data(), g_dxgiWidth, g_dxgiHeight,
                outBuffer, outX, outY, outWidth, outHeight
            );
        }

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

        if (!encodeJpeg) {
            outBuffer.clear();
            return true;
        }

        const unsigned char* cropStartPtr =
            reinterpret_cast<const unsigned char*>(&g_dxgiPrevPixels[static_cast<size_t>(outY) * g_dxgiWidth + outX]);
        const int prevPitchBytes = g_dxgiWidth * static_cast<int>(sizeof(uint32_t));

        int changedArea = outWidth * outHeight;
        CompressionConfig cfg = GetCompressionConfig(changedArea, pixelsCount);

        RecordRefinementArea(outX, outY, outWidth, outHeight, cfg.quality);

        int compressRes = tjCompress2(
            g_tjCompressor,
            cropStartPtr,
            outWidth,
            prevPitchBytes,
            outHeight,
            TJPF_BGRX,
            &g_jpegBuf,
            &g_jpegBufSize,
            cfg.subsamp,
            cfg.quality,
            TJFLAG_FASTDCT | TJFLAG_FASTUPSAMPLE
        );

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

    bool CaptureGdiFrame(std::vector<char>& outBuffer, int& outX, int& outY, int& outWidth, int& outHeight, bool encodeJpeg) {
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
            if (!encodeJpeg) return false;
            return TryEncodePendingRefinement(
                g_gdiPrevPixels.data(), g_gdiWidth, g_gdiHeight,
                outBuffer, outX, outY, outWidth, outHeight
            );
        }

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

        if (!encodeJpeg) {
            outBuffer.clear();
            return true;
        }

        const unsigned char* cropStartPtr = (const unsigned char*)(g_dibPixels + (outY * g_gdiWidth) + outX);
        int pitch = g_gdiWidth * 4;

        int changedArea = outWidth * outHeight;
        CompressionConfig cfg = GetCompressionConfig(changedArea, pixelsCount);

        RecordRefinementArea(outX, outY, outWidth, outHeight, cfg.quality);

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
        g_refineBounds = { 0, 0, 0, 0 };
        g_dxgiRetryFailures = 0;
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

    bool CaptureFrame(std::vector<char>& outBuffer, int& outX, int& outY, int& outWidth, int& outHeight, bool encodeJpeg) {
        if (!g_isInitialized) return false;

        if (g_useDxgi) {
            bool ok = CaptureDxgiFrame(outBuffer, outX, outY, outWidth, outHeight, encodeJpeg);
            if (!ok && !g_dxgiDupl) {
                return CaptureGdiFrame(outBuffer, outX, outY, outWidth, outHeight, encodeJpeg);
            }
            return ok;
        } else {
            return CaptureGdiFrame(outBuffer, outX, outY, outWidth, outHeight, encodeJpeg);
        }
    }

    void ForceFullFrame() {
        g_forceFullFrame.store(true, std::memory_order_release);
    }

    void Cleanup() {
        if (!g_isInitialized) return;

        g_needsRefinement = false;
        g_refineBounds = { 0, 0, 0, 0 };
        g_dxgiRetryFailures = 0;

        CleanupDxgi(false);
        CleanupGdi();
        RestoreThreadDesktopIfAttached();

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

    void Shutdown() {
        Cleanup();
        CleanupDxgi(true);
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

    bool IsUsingDxgi() {
        return g_isInitialized && g_useDxgi && (g_dxgiDupl != nullptr);
    }
}
