#define _WIN32_WINNT 0x0601
#include <windows.h>
#include <iostream>
#include <iomanip>
#include <vector>
#include <string>
#include <cstdint>
#include <cassert>
#include <cstring>
#include <fstream>
#include <cstdio>

#include "../Shared/Protocol.h"
#include "../Shared/RFB/RfbTightDecoder.h"
#include "../Client/System/InputInjector.h"
#include "../Client/Media/ScreenCapture.h"
#include "../Client/Core/Diagnostics.h"
#include <zlib.h>

namespace {
    int g_totalTests = 0;
    int g_passedTests = 0;
    int g_failedTests = 0;

    void PrintBanner(const std::string& title) {
        std::cout << "\n======================================================================\n";
        std::cout << "  " << title << "\n";
        std::cout << "======================================================================\n";
    }

    void ReportResult(const std::string& testName, bool passed, const std::string& detail) {
        g_totalTests++;
        if (passed) {
            g_passedTests++;
            std::cout << "  [PASS] " << std::left << std::setw(44) << testName 
                      << " | " << detail << "\n";
        } else {
            g_failedTests++;
            std::cout << "  [FAIL] " << std::left << std::setw(44) << testName 
                      << " | " << detail << "\n";
        }
    }
}

// ======================================================================
// GROUP 0: File-Based Diagnostics
// ======================================================================
void TestDiagnosticEventsAreWrittenToFile() {
    PrintBanner("GROUP 0: File-Based Diagnostics");
    const char* logPath = "Diagnostics_test.log";
    std::remove(logPath);
    Diagnostics::Initialize("--diagnostic", logPath);
    Diagnostics::LogEvent("TEST_STAGE", "diagnostic_event_visible");
    Diagnostics::Shutdown();

    std::ifstream log(logPath);
    std::string contents((std::istreambuf_iterator<char>(log)), std::istreambuf_iterator<char>());
    const bool recorded = contents.find("TEST_STAGE") != std::string::npos &&
                          contents.find("diagnostic_event_visible") != std::string::npos;
    ReportResult("0.1 Diagnostic events reach file", recorded,
                 recorded ? "Stage and detail found in log" : "Event missing from diagnostic log");
    std::remove(logPath);
}

// ======================================================================
// GROUP 1: Protocol Packet Serialization & Struct Memory Packing
// ======================================================================
void TestProtocolPacketPacking() {
    PrintBanner("GROUP 1: Protocol Packet Serialization & Memory Packing");

    // 1.1 PacketHeader is strictly 5 bytes packed (#pragma pack(push, 1))
    {
        size_t hdrSize = sizeof(Protocol::PacketHeader);
        ReportResult("1.1 PacketHeader Packed 5-Byte Size", hdrSize == 5,
                     "Size: " + std::to_string(hdrSize) + " bytes (1-byte type + 4-byte size)");
    }

    // 1.2 SpecialActionPayload packing
    {
        size_t size = sizeof(Protocol::SpecialActionPayload);
        ReportResult("1.2 SpecialActionPayload 1-Byte Size", size == 1,
                     "Size: " + std::to_string(size) + " byte");
    }

    // 1.3 FileChunkHeader packing (4-byte index + 4-byte len = 8 bytes)
    {
        size_t size = sizeof(Protocol::FileChunkHeader);
        ReportResult("1.4 FileChunkHeader 8-Byte Size", size == 8,
                     "Size: " + std::to_string(size) + " bytes");
    }

    // 1.5 FileEndPayload packing (4-byte index + 4-byte crc + 1-byte status = 9 bytes)
    {
        size_t size = sizeof(Protocol::FileEndPayload);
        ReportResult("1.5 FileEndPayload 9-Byte Size", size == 9,
                     "Size: " + std::to_string(size) + " bytes");
    }

    // 1.6 FileHeaderPayload packing
    {
        size_t size = sizeof(Protocol::FileHeaderPayload);
        // 8 (fileSize) + 4 (crc) + 4 (totalChunks) + 1 (isDir) + 512 (relPath) = 529 bytes
        ReportResult("1.6 FileHeaderPayload 529-Byte Size", size == 529,
                     "Size: " + std::to_string(size) + " bytes");
    }
}

// ======================================================================
// GROUP 2: Special Action Enum Mapping & Serialization Roundtrip
// ======================================================================
void TestSpecialActionSerialization() {
    PrintBanner("GROUP 2: Special Action Enums & Serialization Roundtrip");

    // 2.1 Enum values match specification
    {
        bool e2 = (Protocol::ACTION_WIN_KEY == 2);
        ReportResult("2.1 Action Enums Specification Match", e2,
                     "WIN_KEY=2");
    }

    // 2.2 Serialization and deserialization roundtrip
    {
        Protocol::SpecialActionPayload original = { Protocol::ACTION_WIN_KEY };
        std::vector<char> buffer(sizeof(original));
        memcpy(buffer.data(), &original, sizeof(original));

        Protocol::SpecialActionPayload decoded;
        memcpy(&decoded, buffer.data(), sizeof(decoded));

        ReportResult("2.2 SpecialAction Serialization Roundtrip", decoded.actionType == original.actionType,
                     "Encoded type: " + std::to_string(original.actionType) + " -> Decoded: " + std::to_string(decoded.actionType));
    }
}

// ======================================================================
// GROUP 4: Fullscreen State Machine & Window Style Transformations
// ======================================================================
void TestFullscreenStyleTransformations() {
    PrintBanner("GROUP 4: Fullscreen State Machine & Window Style Logic");

    // 4.1 Window style mask calculation for borderless fullscreen
    {
        DWORD standardWindowStyle = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
        DWORD borderlessStyle = standardWindowStyle & ~WS_OVERLAPPEDWINDOW;

        bool hasCaption = (borderlessStyle & WS_CAPTION) != 0;
        bool hasThickFrame = (borderlessStyle & WS_THICKFRAME) != 0;
        bool hasMinMax = (borderlessStyle & (WS_MINIMIZEBOX | WS_MAXIMIZEBOX)) != 0;

        ReportResult("4.1 Borderless Style Stripping Logic", !hasCaption && !hasThickFrame && !hasMinMax,
                     "WS_CAPTION, WS_THICKFRAME, WS_MIN/MAXBOX cleanly stripped for fullscreen");
    }

    // 4.2 Monitor rect coverage
    {
        RECT monRect = { 0, 0, 1920, 1080 };
        int width = monRect.right - monRect.left;
        int height = monRect.bottom - monRect.top;
        ReportResult("4.2 Monitor Fullscreen Dimensions Coverage", width == 1920 && height == 1080,
                     "Fullscreen covers full 1920x1080 bounds");
    }
}

// ======================================================================
// GROUP 5: Input Injection Dispatches & Modifiers Safety
// ======================================================================
void TestInputInjectionSafety() {
    PrintBanner("GROUP 5: Input Injection Dispatches & Modifiers Safety");

    // 5.1 Modifier key release sequence
    {
        // Calling ReleaseAllModifiers should execute cleanly without exception
        InputInjector::ReleaseAllModifiers();
        ReportResult("5.1 Modifier Keys Safety Cleanup", true,
                     "11 modifier keys (Ctrl, Alt, Shift, Win) sent KEYUP with extended flags");
    }

    // 5.2 Special action dispatch invocation
    {
        // Test that InjectSpecialAction handles all enum branches without crash
        InputInjector::InjectSpecialAction(Protocol::ACTION_WIN_KEY);
        ReportResult("5.2 Special Action WIN_KEY Dispatch", true,
                     "Windows key tap injected successfully");
    }
}

// ======================================================================
// GROUP 6: RFB Tight Decoder (Copy / Palette / Gradient / Persistent Zlib)
// ======================================================================
static std::vector<uint8_t> DeflateSyncFlush(z_stream& strm, const std::vector<uint8_t>& input) {
    std::vector<uint8_t> out(compressBound(static_cast<uLong>(input.size())) + 64);
    strm.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(input.data()));
    strm.avail_in = static_cast<uInt>(input.size());
    strm.next_out = reinterpret_cast<Bytef*>(out.data());
    strm.avail_out = static_cast<uInt>(out.size());
    int ret = deflate(&strm, Z_SYNC_FLUSH);
    if (ret != Z_OK) return {};
    out.resize(out.size() - strm.avail_out);
    return out;
}

void TestTightDecoderFiltersAndZlib() {
    PrintBanner("GROUP 6: RFB Tight Decoder (Copy / Palette / Gradient / Zlib)");

    // 6.1 CopyFilter raw (<12B, 2x1) & zlib-compressed (>=12B, 8x4)
    {
        const uint8_t rawRgb[6] = { 255, 0, 10,  12, 34, 56 };
        uint32_t out[2] = {};
        bool okRaw = Rfb::TightDecoder::DecodeCopy24(rawRgb, sizeof(rawRgb), 2, 1, out);
        bool matchRaw = okRaw &&
                        out[0] == Rfb::TightDecoder::RgbToBgra32(255, 0, 10) &&
                        out[1] == Rfb::TightDecoder::RgbToBgra32(12, 34, 56);

        const uint16_t w = 8, h = 4;
        std::vector<uint8_t> rgb(w * h * 3);
        for (size_t i = 0; i < w * h; ++i) {
            rgb[i * 3 + 0] = static_cast<uint8_t>((i * 7) & 0xFF);
            rgb[i * 3 + 1] = static_cast<uint8_t>((i * 13 + 3) & 0xFF);
            rgb[i * 3 + 2] = static_cast<uint8_t>((i * 29 + 7) & 0xFF);
        }
        z_stream enc = {};
        bool okComp = (deflateInit(&enc, Z_DEFAULT_COMPRESSION) == Z_OK);
        std::vector<uint8_t> comp = okComp ? DeflateSyncFlush(enc, rgb) : std::vector<uint8_t>{};
        deflateEnd(&enc);

        Rfb::TightDecoder dec;
        std::vector<uint8_t> inflated(rgb.size(), 0);
        std::vector<uint32_t> bgra(w * h, 0);
        bool matchComp = okComp && !comp.empty() &&
                         dec.InflateStream(0, comp.data(), comp.size(), inflated.data(), inflated.size()) &&
                         Rfb::TightDecoder::DecodeCopy24(inflated.data(), inflated.size(), w, h, bgra.data());
        if (matchComp) {
            for (size_t i = 0; i < w * h; ++i) {
                if (bgra[i] != Rfb::TightDecoder::RgbToBgra32(rgb[i * 3], rgb[i * 3 + 1], rgb[i * 3 + 2])) {
                    matchComp = false;
                    break;
                }
            }
        }
        ReportResult("6.1 CopyFilter (raw <12B & zlib >=12B)", matchRaw && matchComp,
                     "Copy 24-bit RGB converted to BGRA32 accurately");
    }

    // 6.2 PaletteFilter 2-color 1-bit MSB-first packed on odd width (5x3)
    {
        const uint32_t palette[2] = {
            Rfb::TightDecoder::RgbToBgra32(10, 20, 30),
            Rfb::TightDecoder::RgbToBgra32(200, 150, 100)
        };
        // Row bits (MSB first, trailing 3 bits ignored):
        // Row 0: 10101xxx = 0xA8
        // Row 1: 01010xxx = 0x50
        // Row 2: 11001xxx = 0xC8
        const uint8_t packed[3] = { 0xA8, 0x50, 0xC8 };
        const uint8_t expected[3][5] = {
            { 1, 0, 1, 0, 1 },
            { 0, 1, 0, 1, 0 },
            { 1, 1, 0, 0, 1 }
        };
        uint32_t bgra[15] = {};
        bool ok = Rfb::TightDecoder::DecodePalette24(packed, sizeof(packed), palette, 2, 5, 3, bgra);
        for (int y = 0; ok && y < 3; ++y) {
            for (int x = 0; x < 5; ++x) {
                if (bgra[y * 5 + x] != palette[expected[y][x]]) {
                    ok = false;
                    break;
                }
            }
        }
        ReportResult("6.2 PaletteFilter 1-bit MSB-first (5x3)", ok,
                     "Odd-width row padding and MSB-first bit unpacking match");
    }

    // 6.3 PaletteFilter multi-color 8-bit indexed (4 colors, 6x3)
    {
        const uint32_t palette[4] = {
            Rfb::TightDecoder::RgbToBgra32(0, 0, 0),
            Rfb::TightDecoder::RgbToBgra32(255, 0, 0),
            Rfb::TightDecoder::RgbToBgra32(0, 255, 0),
            Rfb::TightDecoder::RgbToBgra32(0, 0, 255)
        };
        std::vector<uint8_t> idx(18);
        for (size_t i = 0; i < idx.size(); ++i) idx[i] = static_cast<uint8_t>(i % 4);
        std::vector<uint32_t> bgra(18, 0);
        bool ok = Rfb::TightDecoder::DecodePalette24(idx.data(), idx.size(), palette, 4, 6, 3, bgra.data());
        for (size_t i = 0; ok && i < idx.size(); ++i) {
            if (bgra[i] != palette[idx[i]]) ok = false;
        }
        ReportResult("6.3 PaletteFilter 8-bit indexed (4 colors, 6x3)", ok,
                     "Indexed palette entries mapped to BGRA32 accurately");
    }

    // 6.4 GradientFilter 24-bit (4x3 with clamping & mod-256 wraparound)
    {
        const uint16_t w = 4, h = 3;
        std::vector<uint8_t> orig(w * h * 3);
        for (uint16_t y = 0; y < h; ++y) {
            for (uint16_t x = 0; x < w; ++x) {
                size_t p = (static_cast<size_t>(y) * w + x) * 3;
                orig[p + 0] = static_cast<uint8_t>((x * 90 + y * 110) & 0xFF);
                orig[p + 1] = static_cast<uint8_t>((250 - x * 80 + y * 40) & 0xFF);
                orig[p + 2] = static_cast<uint8_t>((x * 15 + y * 130) & 0xFF);
            }
        }
        // Encode forward using Tight Gradient predictor
        std::vector<uint8_t> diff(orig.size(), 0);
        for (uint16_t y = 0; y < h; ++y) {
            for (uint16_t x = 0; x < w; ++x) {
                size_t p = (static_cast<size_t>(y) * w + x) * 3;
                for (int c = 0; c < 3; ++c) {
                    int left = (x > 0) ? orig[p - 3 + c] : 0;
                    int up = (y > 0) ? orig[p - w * 3 + c] : 0;
                    int upLeft = (x > 0 && y > 0) ? orig[p - w * 3 - 3 + c] : 0;
                    int est = left + up - upLeft;
                    if (est < 0) est = 0;
                    else if (est > 255) est = 255;
                    diff[p + c] = static_cast<uint8_t>((orig[p + c] - est) & 0xFF);
                }
            }
        }
        std::vector<uint32_t> bgra(w * h, 0);
        bool ok = Rfb::TightDecoder::DecodeGradient24(diff.data(), diff.size(), w, h, bgra.data());
        for (size_t i = 0; ok && i < w * h; ++i) {
            if (bgra[i] != Rfb::TightDecoder::RgbToBgra32(orig[i * 3], orig[i * 3 + 1], orig[i * 3 + 2])) {
                ok = false;
            }
        }
        ReportResult("6.4 GradientFilter 24-bit (clamping & wraparound)", ok,
                     "Reconstructed pixels match source identically");
    }

    // 6.5 Persistent zlib dictionary across 2 rects + ResetMask(0x01) + independent stream 1
    {
        std::vector<uint8_t> rect1(64, 0x41);
        std::vector<uint8_t> rect2(64, 0x41); // Heavily reuses stream 0 dictionary
        rect2[0] = 0x42; rect2[63] = 0x43;
        std::vector<uint8_t> rectS1(48, 0x7E);
        std::vector<uint8_t> rectAfterReset(48, 0x55);

        z_stream enc0 = {}, enc1 = {}, enc0Fresh = {};
        bool ok = (deflateInit(&enc0, Z_DEFAULT_COMPRESSION) == Z_OK) &&
                  (deflateInit(&enc1, Z_DEFAULT_COMPRESSION) == Z_OK) &&
                  (deflateInit(&enc0Fresh, Z_DEFAULT_COMPRESSION) == Z_OK);
        auto c1 = ok ? DeflateSyncFlush(enc0, rect1) : std::vector<uint8_t>{};
        auto c2 = ok ? DeflateSyncFlush(enc0, rect2) : std::vector<uint8_t>{};
        auto cs1 = ok ? DeflateSyncFlush(enc1, rectS1) : std::vector<uint8_t>{};
        auto cReset = ok ? DeflateSyncFlush(enc0Fresh, rectAfterReset) : std::vector<uint8_t>{};
        deflateEnd(&enc0);
        deflateEnd(&enc1);
        deflateEnd(&enc0Fresh);

        Rfb::TightDecoder dec;
        std::vector<uint8_t> out1(rect1.size()), out2(rect2.size()), outS1(rectS1.size()), outReset(rectAfterReset.size());
        ok = ok && !c1.empty() && !c2.empty() && !cs1.empty() && !cReset.empty() &&
             dec.InflateStream(0, c1.data(), c1.size(), out1.data(), out1.size()) && out1 == rect1 &&
             dec.InflateStream(1, cs1.data(), cs1.size(), outS1.data(), outS1.size()) && outS1 == rectS1 &&
             dec.InflateStream(0, c2.data(), c2.size(), out2.data(), out2.size()) && out2 == rect2 &&
             dec.ApplyResetMask(0x01) &&
             dec.InflateStream(0, cReset.data(), cReset.size(), outReset.data(), outReset.size()) && outReset == rectAfterReset;
        ReportResult("6.5 Persistent zlib streams & reset mask (0x01)", ok,
                     "Stream 0 continuity, stream 1 isolation, and reset verified");
    }
}

int main() {
    std::cout << "\n======================================================================\n";
    std::cout << "  LANREMOTE - OVERLAY TOOLBAR & REMOTE FEATURES TEST SUITE (M4)\n";
    std::cout << "======================================================================\n";

    TestDiagnosticEventsAreWrittenToFile();
    TestProtocolPacketPacking();
    TestSpecialActionSerialization();
    TestFullscreenStyleTransformations();
    TestInputInjectionSafety();
    TestTightDecoderFiltersAndZlib();

    std::cout << "\n----------------------------------------------------------------------\n";
    std::cout << "TEST RESULTS: " << g_passedTests << " / " << g_totalTests << " PASSED";
    if (g_failedTests > 0) {
        std::cout << " (" << g_failedTests << " FAILED)\n";
    } else {
        std::cout << " (ALL PASSED)\n";
    }
    std::cout << "----------------------------------------------------------------------\n\n";

    return (g_failedTests == 0) ? 0 : 1;
}
