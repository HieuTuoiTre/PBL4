#pragma once

#include <cstddef>
#include <cstdint>

namespace Diagnostics {

void Initialize(const char* commandLine, const char* logPath = nullptr);
void Shutdown();
bool IsEnabled();
void SetCaptureEngine(const char* engineName);
void LogEvent(const char* stage, const char* detail);
void RecordFrame(double captureEncodeMs, double sendMs, std::size_t frameBytes,
                  int rectWidth, int rectHeight, int screenWidth, int screenHeight);
void RecordDroppedFrame();

} // namespace Diagnostics
