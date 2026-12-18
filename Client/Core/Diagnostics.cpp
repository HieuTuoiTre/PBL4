#include "Diagnostics.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>

namespace Diagnostics {
namespace {
std::atomic<bool> g_enabled(false);
std::mutex g_mutex;
std::ofstream g_log;
std::string g_engine = "unknown";
std::uint64_t g_frames = 0;
double g_captureEncodeMs = 0.0;
double g_sendMs = 0.0;
std::size_t g_frameBytes = 0;
std::uint64_t g_sendCount = 0;
std::uint64_t g_droppedFrames = 0;
std::size_t g_rectPixels = 0;
std::size_t g_screenPixels = 0;
int g_lastRectWidth = 0;
int g_lastRectHeight = 0;
int g_lastScreenWidth = 0;
int g_lastScreenHeight = 0;
std::chrono::steady_clock::time_point g_windowStart;

bool HasDiagnosticFlag(const char* commandLine) {
    if (!commandLine) return false;
    return std::strstr(commandLine, "--diagnostic") != nullptr;
}

void FlushWindowLocked(const std::chrono::steady_clock::time_point now) {
    if (!g_log.is_open() || g_frames == 0) return;

    const double elapsed = std::chrono::duration<double>(now - g_windowStart).count();
    const double seconds = std::max(elapsed, 0.001);
    const double avgRectPixels = static_cast<double>(g_rectPixels) / static_cast<double>(g_frames);
    const double avgScreenPixels = static_cast<double>(g_screenPixels) / static_cast<double>(g_frames);
    const double rectPercent = avgScreenPixels > 0.0 ? (avgRectPixels * 100.0 / avgScreenPixels) : 0.0;
    const double sendMbps = (static_cast<double>(g_frameBytes) * 8.0 / seconds) / 1000000.0;
    g_log << "engine=" << g_engine
          << " capture_fps=" << (static_cast<double>(g_frames) / seconds)
          << " send_fps=" << (static_cast<double>(g_sendCount) / seconds)
          << " dropped=" << g_droppedFrames
          << " capture_encode_ms=" << (g_captureEncodeMs / static_cast<double>(g_frames))
          << " send_ms=" << (g_sendCount > 0 ? g_sendMs / static_cast<double>(g_sendCount) : 0.0)
          << " throughput_mbps=" << sendMbps
          << " frame_kb=" << (static_cast<double>(g_frameBytes) / static_cast<double>(g_frames) / 1024.0)
          << " rect=" << g_lastRectWidth << "x" << g_lastRectHeight
          << " screen=" << g_lastScreenWidth << "x" << g_lastScreenHeight
          << " rect_percent=" << rectPercent
          << "\n";
    g_log.flush();

    g_frames = 0;
    g_captureEncodeMs = 0.0;
    g_sendMs = 0.0;
    g_frameBytes = 0;
    g_sendCount = 0;
    g_droppedFrames = 0;
    g_rectPixels = 0;
    g_screenPixels = 0;
    g_windowStart = now;
}
} // namespace

void Initialize(const char* commandLine, const char* logPath) {
    if (!HasDiagnosticFlag(commandLine)) return;

    std::lock_guard<std::mutex> lock(g_mutex);
    g_log.open((logPath && *logPath) ? logPath : "Client_diagnostic.log", std::ios::out | std::ios::trunc);
    if (!g_log.is_open()) return;

    g_enabled.store(true, std::memory_order_release);
    g_windowStart = std::chrono::steady_clock::now();
    g_log << "# LANRemote diagnostic log\n";
    g_log << "# Started=" << GetTickCount64() << "\n";
    g_log.flush();
}

void Shutdown() {
    if (!g_enabled.exchange(false, std::memory_order_acq_rel)) return;

    std::lock_guard<std::mutex> lock(g_mutex);
    FlushWindowLocked(std::chrono::steady_clock::now());
    if (g_log.is_open()) g_log.close();
}

bool IsEnabled() {
    return g_enabled.load(std::memory_order_acquire);
}

void SetCaptureEngine(const char* engineName) {
    if (!IsEnabled() || !engineName) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_engine = engineName;
}

void LogEvent(const char* stage, const char* detail) {
    if (!IsEnabled() || !stage) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_log.is_open()) return;
    g_log << "event_ms=" << GetTickCount64() << " stage=" << stage;
    if (detail && *detail) g_log << " detail=\"" << detail << "\"";
    g_log << "\n";
    g_log.flush();
}

void RecordFrame(double captureEncodeMs, double sendMs, std::size_t frameBytes,
                  int rectWidth, int rectHeight, int screenWidth, int screenHeight) {
    if (!IsEnabled()) return;

    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(g_mutex);
    ++g_frames;
    g_captureEncodeMs += std::max(0.0, captureEncodeMs);
    g_frameBytes += frameBytes;
    ++g_sendCount;
    g_sendMs += std::max(0.0, sendMs);
    g_lastRectWidth = rectWidth;
    g_lastRectHeight = rectHeight;
    g_lastScreenWidth = screenWidth;
    g_lastScreenHeight = screenHeight;
    if (rectWidth > 0 && rectHeight > 0) {
        g_rectPixels += static_cast<std::size_t>(rectWidth) * static_cast<std::size_t>(rectHeight);
    }
    if (screenWidth > 0 && screenHeight > 0) {
        g_screenPixels += static_cast<std::size_t>(screenWidth) * static_cast<std::size_t>(screenHeight);
    }

    if (std::chrono::duration_cast<std::chrono::milliseconds>(now - g_windowStart).count() >= 1000) {
        FlushWindowLocked(now);
    }
}

void RecordDroppedFrame() {
    if (!IsEnabled()) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    ++g_droppedFrames;
}

} // namespace Diagnostics
