#include "AudioPlayer.h"

#include <mmsystem.h>

#include <vector>

#include <cstdint>

#include <cstring>
#include <algorithm>
#include <cmath>
#include <atomic>

#define AUDIO_RING_SIZE 16
#define SAMPLES_PER_CHUNK 960  // 40ms ở 24.000 Hz, Mono 16-bit (960 frames * 1 channel = 960 samples = 1920 bytes)
#define PREBUFFER_CHUNKS 3     // Đệm trước ~120ms để chống jitter mạng mượt mà
#define MAX_INFLIGHT_CHUNKS 6  // Tối đa 240ms xếp hàng trong waveOut driver
#define MAX_STAGING_CHUNKS 4   // Ngưỡng tràn 160ms trong staging buffer
#define TRIM_TARGET_CHUNKS 2   // Khi xả, giữ lại 80ms mới nhất để tạo hysteresis
#define FADE_IN_SAMPLES 96     // Fade-in tuyến tính 4ms sau khi bỏ gói âm thanh cũ

namespace {

    typedef MMRESULT (WINAPI *PFN_waveOutOpen)(LPHWAVEOUT, UINT, LPCWAVEFORMATEX, DWORD_PTR, DWORD_PTR, DWORD);
    typedef MMRESULT (WINAPI *PFN_waveOutPrepareHeader)(HWAVEOUT, LPWAVEHDR, UINT);
    typedef MMRESULT (WINAPI *PFN_waveOutWrite)(HWAVEOUT, LPWAVEHDR, UINT);
    typedef MMRESULT (WINAPI *PFN_waveOutUnprepareHeader)(HWAVEOUT, LPWAVEHDR, UINT);
    typedef MMRESULT (WINAPI *PFN_waveOutReset)(HWAVEOUT);
    typedef MMRESULT (WINAPI *PFN_waveOutClose)(HWAVEOUT);

    HMODULE g_hWinMM = NULL;

    PFN_waveOutOpen pWaveOutOpen = nullptr;
    PFN_waveOutPrepareHeader pWaveOutPrepareHeader = nullptr;
    PFN_waveOutWrite pWaveOutWrite = nullptr;
    PFN_waveOutUnprepareHeader pWaveOutUnprepareHeader = nullptr;
    PFN_waveOutReset pWaveOutReset = nullptr;
    PFN_waveOutClose pWaveOutClose = nullptr;

    HWAVEOUT g_hWaveOut = NULL;

    WAVEHDR g_waveHeaders[AUDIO_RING_SIZE] = {};

    std::vector<int16_t> g_audioBuffers[AUDIO_RING_SIZE];

    std::vector<int16_t> g_stagingBuffer;

    std::vector<int16_t> g_amplifiedScratch;

    int g_audioIdx = 0;

    std::atomic<bool> g_isMuted{false};

    bool g_prebuffering = true;

    bool g_droppedStale = false;

    uint64_t g_lastPlayTickMs = 0;

    std::atomic<float> g_volume{1.5f};

    std::atomic<bool> g_needReset{false};

    CRITICAL_SECTION g_audioCs;

    bool g_csInitialized = false;
}

namespace AudioPlayer {

    void Initialize(bool defaultMuted) {

        if (!g_csInitialized) {
            InitializeCriticalSection(&g_audioCs);
            g_csInitialized = true;
        }

        EnterCriticalSection(&g_audioCs);

        if (g_hWaveOut) {
            if (pWaveOutReset) pWaveOutReset(g_hWaveOut);
            for (int i = 0; i < AUDIO_RING_SIZE; i++) {
                if (g_waveHeaders[i].dwFlags & WHDR_PREPARED && pWaveOutUnprepareHeader) {
                    pWaveOutUnprepareHeader(g_hWaveOut, &g_waveHeaders[i], sizeof(WAVEHDR));
                }
            }
            if (pWaveOutClose) pWaveOutClose(g_hWaveOut);
            g_hWaveOut = NULL;
        }

        g_isMuted.store(defaultMuted, std::memory_order_release);
        g_needReset.store(false, std::memory_order_release);
        g_prebuffering = true;
        g_droppedStale = false;
        g_lastPlayTickMs = 0;
        g_audioIdx = 0;
        g_stagingBuffer.clear();
        g_stagingBuffer.reserve(SAMPLES_PER_CHUNK * 6);
        g_amplifiedScratch.reserve(SAMPLES_PER_CHUNK * 4);

        for (int i = 0; i < AUDIO_RING_SIZE; i++) {
            memset(&g_waveHeaders[i], 0, sizeof(WAVEHDR));
            g_audioBuffers[i].assign(SAMPLES_PER_CHUNK, 0);
        }

        if (!g_hWinMM) {
            g_hWinMM = LoadLibraryA("winmm.dll");
        }
        if (g_hWinMM) {

            pWaveOutOpen = (PFN_waveOutOpen)GetProcAddress(g_hWinMM, "waveOutOpen");
            pWaveOutPrepareHeader = (PFN_waveOutPrepareHeader)GetProcAddress(g_hWinMM, "waveOutPrepareHeader");
            pWaveOutWrite = (PFN_waveOutWrite)GetProcAddress(g_hWinMM, "waveOutWrite");
            pWaveOutUnprepareHeader = (PFN_waveOutUnprepareHeader)GetProcAddress(g_hWinMM, "waveOutUnprepareHeader");
            pWaveOutReset = (PFN_waveOutReset)GetProcAddress(g_hWinMM, "waveOutReset");
            pWaveOutClose = (PFN_waveOutClose)GetProcAddress(g_hWinMM, "waveOutClose");

            if (pWaveOutOpen) {

                WAVEFORMATEX wfx = {};
                wfx.wFormatTag = WAVE_FORMAT_PCM;
                wfx.nChannels = 1;              // Mono
                wfx.nSamplesPerSec = 24000;      // 24 kHz Mono
                wfx.wBitsPerSample = 16;         // 16-bit
                wfx.nBlockAlign = (wfx.nChannels * wfx.wBitsPerSample) / 8; // 2 bytes/frame
                wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign; // 48.000 B/s

                MMRESULT mmr = pWaveOutOpen(&g_hWaveOut, WAVE_MAPPER, &wfx, 0, 0, CALLBACK_NULL);
                if (mmr != MMSYSERR_NOERROR) {
                    g_hWaveOut = NULL;
                }
            }
        }
        LeaveCriticalSection(&g_audioCs);
    }

    void PlayChunk(const char* rawData, int byteSize) {
        if (!g_csInitialized || byteSize <= 0 || !rawData) return;

        EnterCriticalSection(&g_audioCs);

        if (g_needReset.exchange(false, std::memory_order_acq_rel)) {
            if (g_hWaveOut && pWaveOutReset) {
                pWaveOutReset(g_hWaveOut);
            }
            g_stagingBuffer.clear();
            g_prebuffering = true;
            g_droppedStale = false;
            g_lastPlayTickMs = 0;
        }

        if (!g_hWaveOut || g_isMuted.load(std::memory_order_acquire)) {
            LeaveCriticalSection(&g_audioCs);
            return;
        }

        // Dữ liệu nhận từ Client đã được chuẩn hóa về 16-bit PCM Mono 24kHz
        const int16_t* pcmSamples = (const int16_t*)rawData;
        int sampleCount = byteSize / (int)sizeof(int16_t);

        float gain = g_volume.load(std::memory_order_acquire);
        if (gain != 1.0f) {
            g_amplifiedScratch.resize(sampleCount);
            const float THRESHOLD = 26000.0f;
            for (int i = 0; i < sampleCount; i++) {
                float x = pcmSamples[i] * gain;

                if (x > THRESHOLD) {
                    float excess = x - THRESHOLD;
                    x = THRESHOLD + (32767.0f - THRESHOLD) * std::tanh(excess / (32767.0f - THRESHOLD));
                } else if (x < -THRESHOLD) {
                    float excess = -x - THRESHOLD;
                    x = -THRESHOLD - (32767.0f - THRESHOLD) * std::tanh(excess / (32767.0f - THRESHOLD));
                }

                g_amplifiedScratch[i] = (int16_t)std::clamp(x, -32768.0f, 32767.0f);
            }

            g_stagingBuffer.insert(g_stagingBuffer.end(), g_amplifiedScratch.begin(), g_amplifiedScratch.end());
        } else {

            g_stagingBuffer.insert(g_stagingBuffer.end(), pcmSamples, pcmSamples + sampleCount);
        }

        const uint64_t nowMs = GetTickCount64();
        int inFlight = 0;
        for (int i = 0; i < AUDIO_RING_SIZE; i++) {
            const WAVEHDR& h = g_waveHeaders[i];
            if ((h.dwFlags & WHDR_PREPARED) && !(h.dwFlags & WHDR_DONE)) {
                inFlight++;
            }
        }
        // Chỉ prebuffer lại khi thực sự bị gián đoạn >= 250ms, tránh khựng khi jitter nhẹ
        if (inFlight == 0 && !g_prebuffering && g_lastPlayTickMs != 0 && (nowMs - g_lastPlayTickMs) >= 250) {
            g_prebuffering = true;
        }
        g_lastPlayTickMs = nowMs;

        const size_t MAX_PREBUF_SAFETY_SAMPLES = SAMPLES_PER_CHUNK * 8;
        const size_t TRIM_TARGET_SAMPLES = SAMPLES_PER_CHUNK * TRIM_TARGET_CHUNKS;
        if (g_stagingBuffer.size() > MAX_PREBUF_SAFETY_SAMPLES) {
            size_t excess = g_stagingBuffer.size() - TRIM_TARGET_SAMPLES;
            g_stagingBuffer.erase(g_stagingBuffer.begin(), g_stagingBuffer.begin() + excess);
            g_droppedStale = true;
        }

        if (g_prebuffering) {
            if (g_stagingBuffer.size() < (size_t)(SAMPLES_PER_CHUNK * PREBUFFER_CHUNKS)) {
                LeaveCriticalSection(&g_audioCs);
                return;
            }
            g_prebuffering = false;
        }

        while (g_stagingBuffer.size() >= SAMPLES_PER_CHUNK && inFlight < MAX_INFLIGHT_CHUNKS) {

            int targetSlot = -1;
            for (int i = 0; i < AUDIO_RING_SIZE; i++) {
                int idx = (g_audioIdx + i) % AUDIO_RING_SIZE;
                WAVEHDR& h = g_waveHeaders[idx];

                if (!(h.dwFlags & WHDR_PREPARED) || (h.dwFlags & WHDR_DONE)) {
                    targetSlot = idx;
                    break;
                }
            }

            if (targetSlot == -1) {
                break;
            }

            WAVEHDR& hdr = g_waveHeaders[targetSlot];

            if (hdr.dwFlags & WHDR_PREPARED) {
                pWaveOutUnprepareHeader(g_hWaveOut, &hdr, sizeof(WAVEHDR));
            }

            g_audioBuffers[targetSlot].assign(g_stagingBuffer.begin(), g_stagingBuffer.begin() + SAMPLES_PER_CHUNK);

            g_stagingBuffer.erase(g_stagingBuffer.begin(), g_stagingBuffer.begin() + SAMPLES_PER_CHUNK);

            if (g_droppedStale) {
                for (int k = 0; k < FADE_IN_SAMPLES && k < SAMPLES_PER_CHUNK; ++k) {
                    g_audioBuffers[targetSlot][k] = static_cast<int16_t>(
                        g_audioBuffers[targetSlot][k] * (static_cast<float>(k) / static_cast<float>(FADE_IN_SAMPLES))
                    );
                }
                g_droppedStale = false;
            }

            memset(&hdr, 0, sizeof(WAVEHDR));
            hdr.lpData = (LPSTR)g_audioBuffers[targetSlot].data();
            hdr.dwBufferLength = (DWORD)(SAMPLES_PER_CHUNK * sizeof(int16_t));

            if (pWaveOutPrepareHeader(g_hWaveOut, &hdr, sizeof(WAVEHDR)) == MMSYSERR_NOERROR) {
                if (pWaveOutWrite(g_hWaveOut, &hdr, sizeof(WAVEHDR)) == MMSYSERR_NOERROR) {
                    inFlight++;
                }
            }

            g_audioIdx = (targetSlot + 1) % AUDIO_RING_SIZE;
        }

        // Chỉ xả backlog khi driver đầy (inFlight == MAX_INFLIGHT_CHUNKS) và staging vượt MAX_STAGING_CHUNKS;
        // cắt về TRIM_TARGET_CHUNKS theo hysteresis để không cắt lặp lại liên tiếp gây rè.
        const size_t MAX_STAGING_SAMPLES = SAMPLES_PER_CHUNK * MAX_STAGING_CHUNKS;
        if (g_stagingBuffer.size() > MAX_STAGING_SAMPLES) {
            size_t excess = g_stagingBuffer.size() - TRIM_TARGET_SAMPLES;
            g_stagingBuffer.erase(g_stagingBuffer.begin(), g_stagingBuffer.begin() + excess);
            g_droppedStale = true;
        }

        LeaveCriticalSection(&g_audioCs);
    }

    void ToggleMute() {
        bool nowMuted = !g_isMuted.load(std::memory_order_acquire);
        g_isMuted.store(nowMuted, std::memory_order_release);
        // Reset ngay cả khi mute lẫn unmute để phiên phát mới không mang theo dữ liệu cũ (I-3)
        g_needReset.store(true, std::memory_order_release);
    }

    bool IsMuted() {
        return g_isMuted.load(std::memory_order_acquire);
    }

    void SetVolume(float volume) {
        g_volume.store(std::clamp(volume, 0.0f, 3.0f), std::memory_order_release);
    }

    float GetVolume() {
        return g_volume.load(std::memory_order_acquire);
    }

    void IncreaseVolume() {
        float cur = g_volume.load(std::memory_order_acquire);
        g_volume.store((std::min)(3.0f, cur + 0.1f), std::memory_order_release);
    }

    void DecreaseVolume() {
        float cur = g_volume.load(std::memory_order_acquire);
        g_volume.store((std::max)(0.0f, cur - 0.1f), std::memory_order_release);
    }

    void Cleanup() {
        if (!g_csInitialized) return;
        EnterCriticalSection(&g_audioCs);
        if (g_hWaveOut) {

            if (pWaveOutReset) pWaveOutReset(g_hWaveOut);

            for (int i = 0; i < AUDIO_RING_SIZE; i++) {
                if (g_waveHeaders[i].dwFlags & WHDR_PREPARED && pWaveOutUnprepareHeader) {
                    pWaveOutUnprepareHeader(g_hWaveOut, &g_waveHeaders[i], sizeof(WAVEHDR));
                }
            }

            if (pWaveOutClose) pWaveOutClose(g_hWaveOut);
            g_hWaveOut = NULL;
        }

        if (g_hWinMM) {
            FreeLibrary(g_hWinMM);
            g_hWinMM = NULL;
        }
        pWaveOutOpen = nullptr;
        pWaveOutPrepareHeader = nullptr;
        pWaveOutWrite = nullptr;
        pWaveOutUnprepareHeader = nullptr;
        pWaveOutReset = nullptr;
        pWaveOutClose = nullptr;

        g_stagingBuffer.clear();
        g_amplifiedScratch.clear();
        g_droppedStale = false;
        g_lastPlayTickMs = 0;
        LeaveCriticalSection(&g_audioCs);

        DeleteCriticalSection(&g_audioCs);
        g_csInitialized = false;
    }
}
