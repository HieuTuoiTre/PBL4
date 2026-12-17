#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "AudioCapture.h"
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <thread>
#include <atomic>
#include <vector>
#include <cmath>
#include <algorithm>
#include <cstring>

namespace {
    static const GUID GUID_SUBTYPE_IEEE_FLOAT = 
        { 0x00000003, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };

    // Kích thước chunk chuẩn: 40ms ở 24.000 Hz, Mono 16-bit
    // 24000 frames/s * 0.040 s = 960 frames
    // 960 frames * 1 channel * 2 bytes = 1920 bytes = 960 int16 samples
    const size_t TARGET_CHUNK_BYTES = 1920;

    struct AudioFormatConverter {
        int inChannels = 2;
        int inSampleRate = 48000;
        int inBitsPerSample = 32;
        bool inIsFloat = true;

        double resampleRatio = 2.0; // inSampleRate / 24000.0
        double resamplePos = 0.0;
        float lastInMono = 0.0f;
        std::vector<float> inMonoScratch;

        void Configure(const WAVEFORMATEX* pwfx) {
            inChannels = pwfx->nChannels;
            inSampleRate = pwfx->nSamplesPerSec;
            inBitsPerSample = pwfx->wBitsPerSample;

            inIsFloat = (pwfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT);
            if (pwfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE && pwfx->cbSize >= 22) {
                const WAVEFORMATEXTENSIBLE* pExt = (const WAVEFORMATEXTENSIBLE*)pwfx;
                if (IsEqualGUID(pExt->SubFormat, GUID_SUBTYPE_IEEE_FLOAT) ||
                    memcmp(&pExt->SubFormat, &GUID_SUBTYPE_IEEE_FLOAT, sizeof(GUID)) == 0) {
                    inIsFloat = true;
                }
            } else if (inBitsPerSample == 32) {
                inIsFloat = true;
            }

            resampleRatio = (double)inSampleRate / 24000.0;
            resamplePos = 0.0;
            lastInMono = 0.0f;
        }

        void Process(const uint8_t* inBytes, int numFrames, bool isSilent, std::vector<int16_t>& outPcm16) {
            if (numFrames <= 0) return;
            int bytesPerFrame = inChannels * (inBitsPerSample / 8);

            // 1. Chuyển đổi các frame đầu vào về dạng Mono Float [-1.0f, 1.0f]
            inMonoScratch.resize(numFrames);
            auto& inMono = inMonoScratch;
            if (isSilent || !inBytes) {
                for (int i = 0; i < numFrames; i++) {
                    inMono[i] = 0.0f;
                }
            } else {
                for (int f = 0; f < numFrames; f++) {
                    const uint8_t* framePtr = inBytes + f * bytesPerFrame;
                    float chSamples[8] = { 0.0f };
                    int maxCh = (std::min)(inChannels, 8);

                    for (int ch = 0; ch < maxCh; ch++) {
                        const uint8_t* samplePtr = framePtr + ch * (inBitsPerSample / 8);
                        if (inIsFloat && inBitsPerSample == 32) {
                            chSamples[ch] = *(const float*)samplePtr;
                        } else if (inBitsPerSample == 16) {
                            chSamples[ch] = *(const int16_t*)samplePtr / 32768.0f;
                        } else if (inBitsPerSample == 24) {
                            int32_t val = (int32_t)(samplePtr[0] | (samplePtr[1] << 8) | ((int8_t)samplePtr[2] << 16));
                            chSamples[ch] = val / 8388608.0f;
                        } else if (inBitsPerSample == 32) {
                            chSamples[ch] = *(const int32_t*)samplePtr / 2147483648.0f;
                        }
                    }

                    float mono = 0.0f;
                    if (inChannels == 1) {
                        mono = chSamples[0];
                    } else if (inChannels == 2) {
                        // Downmix Stereo sang Mono (gộp 2 kênh thành 1)
                        mono = 0.5f * (chSamples[0] + chSamples[1]);
                    } else {
                        // Downmix âm thanh vòm (5.1 / 7.1) về Mono
                        mono = 0.35f * (chSamples[0] + chSamples[1]) + 0.5f * chSamples[2] + 0.25f * (chSamples[4] + chSamples[5]);
                        if (std::abs(mono) > 1.0f) {
                            mono = std::copysign(1.0f, mono);
                        }
                    }
                    inMono[f] = mono;
                }
            }

            // 2. Resample sang 24.000 Hz và chuyển sang int16
            while (resamplePos < (double)numFrames) {
                int idx0 = (int)std::floor(resamplePos);
                double frac = resamplePos - idx0;

                float m0 = inMono[idx0];
                float m1 = (idx0 + 1 < numFrames) ? inMono[idx0 + 1] : inMono[idx0];

                float mInterp = (float)((1.0 - frac) * m0 + frac * m1);

                // 2. Resample sang 24.000 Hz, tự động khuếch đại (Auto-Boost 2.5x + Soft Limiter) và chuyển sang int16
                float boosted = mInterp * 2.5f;
                if (boosted > 0.95f) {
                    boosted = 0.95f + 0.05f * std::tanh((boosted - 0.95f) / 0.05f);
                } else if (boosted < -0.95f) {
                    boosted = -0.95f - 0.05f * std::tanh((-boosted - 0.95f) / 0.05f);
                }
                int16_t sample = (int16_t)std::clamp(boosted * 32767.0f, -32768.0f, 32767.0f);
                outPcm16.push_back(sample);

                resamplePos += resampleRatio;
            }
            resamplePos -= (double)numFrames;
            lastInMono = inMono.back();
        }
    };
}

namespace AudioCapture {

    std::function<void(const char*, int)> callback;
    std::atomic<bool> isRecording(false);
    std::thread audioThread;

    void CaptureLoop() {
        CoInitializeEx(NULL, COINIT_MULTITHREADED);

        while (isRecording) {
            IMMDeviceEnumerator* pEnumerator = NULL;
            IMMDevice* pDevice = NULL;
            IAudioClient* pCaptureAudioClient = NULL;
            IAudioCaptureClient* pCaptureClient = NULL;
            IAudioClient* pSilentRenderClient = NULL;
            IAudioRenderClient* pSilentRenderService = NULL;
            WAVEFORMATEX* pwfx = NULL;
            UINT32 silentBufferFrameCount = 0;

            // 1. Tìm thiết bị âm thanh đầu ra mặc định (Loa / Render Endpoint)
            if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), NULL, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**)&pEnumerator)) || !pEnumerator) {
                Sleep(500);
                continue;
            }

            HRESULT hr = pEnumerator->GetDefaultAudioEndpoint(eRender, eConsole, &pDevice);
            if (FAILED(hr) || !pDevice) {
                hr = pEnumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &pDevice);
            }
            if (FAILED(hr) || !pDevice) {
                pEnumerator->Release();
                Sleep(500);
                continue;
            }

            // 2. Kích hoạt Audio Client để lấy Mix Format gốc của thiết bị
            if (FAILED(pDevice->Activate(__uuidof(IAudioClient), CLSCTX_ALL, NULL, (void**)&pCaptureAudioClient)) || !pCaptureAudioClient) {
                pDevice->Release();
                pEnumerator->Release();
                Sleep(500);
                continue;
            }

            if (FAILED(pCaptureAudioClient->GetMixFormat(&pwfx)) || !pwfx) {
                pCaptureAudioClient->Release();
                pDevice->Release();
                pEnumerator->Release();
                Sleep(500);
                continue;
            }

            // 3. Khởi tạo Silent Render Stream để giữ cho xung nhịp phần cứng WASAPI Loopback luôn chạy liên tục
            if (SUCCEEDED(pDevice->Activate(__uuidof(IAudioClient), CLSCTX_ALL, NULL, (void**)&pSilentRenderClient)) && pSilentRenderClient) {
                if (SUCCEEDED(pSilentRenderClient->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 4000000, 0, pwfx, NULL))) {
                    if (SUCCEEDED(pSilentRenderClient->GetService(__uuidof(IAudioRenderClient), (void**)&pSilentRenderService)) && pSilentRenderService) {
                        pSilentRenderClient->GetBufferSize(&silentBufferFrameCount);
                        BYTE* pSilentData = NULL;
                        if (SUCCEEDED(pSilentRenderService->GetBuffer(silentBufferFrameCount, &pSilentData))) {
                            pSilentRenderService->ReleaseBuffer(silentBufferFrameCount, AUDCLNT_BUFFERFLAGS_SILENT);
                        }
                        pSilentRenderClient->Start();
                    }
                }
            }

            // 4. Khởi tạo WASAPI Loopback Capture (buffer 400ms cân bằng độ trễ và độ ổn định driver)
            hr = pCaptureAudioClient->Initialize(
                AUDCLNT_SHAREMODE_SHARED,
                AUDCLNT_STREAMFLAGS_LOOPBACK,
                4000000,
                0,
                pwfx,
                NULL
            );

            if (FAILED(hr)) {
                if (pSilentRenderClient) {
                    pSilentRenderClient->Stop();
                    pSilentRenderClient->Release();
                }
                if (pSilentRenderService) pSilentRenderService->Release();
                CoTaskMemFree(pwfx);
                pCaptureAudioClient->Release();
                pDevice->Release();
                pEnumerator->Release();
                Sleep(500);
                continue;
            }

            hr = pCaptureAudioClient->GetService(__uuidof(IAudioCaptureClient), (void**)&pCaptureClient);
            if (FAILED(hr) || !pCaptureClient) {
                if (pSilentRenderClient) {
                    pSilentRenderClient->Stop();
                    pSilentRenderClient->Release();
                }
                if (pSilentRenderService) pSilentRenderService->Release();
                CoTaskMemFree(pwfx);
                pCaptureAudioClient->Release();
                pDevice->Release();
                pEnumerator->Release();
                Sleep(500);
                continue;
            }

            AudioFormatConverter converter;
            converter.Configure(pwfx);

            pCaptureAudioClient->Start();

            std::vector<int16_t> accumPcm;
            accumPcm.reserve(960 * 6);
            auto lastCheckDeviceTime = std::chrono::steady_clock::now();

            while (isRecording) {
                // Tự động phát hiện cắm/rút tai nghe: nếu người dùng chuyển thiết bị mặc định (Loa <-> Tai nghe), tái khởi tạo ngay!
                auto nowCheck = std::chrono::steady_clock::now();
                if (std::chrono::duration_cast<std::chrono::milliseconds>(nowCheck - lastCheckDeviceTime).count() >= 500) {
                    lastCheckDeviceTime = nowCheck;
                    IMMDevice* pCurDefault = NULL;
                    if (SUCCEEDED(pEnumerator->GetDefaultAudioEndpoint(eRender, eConsole, &pCurDefault)) && pCurDefault) {
                        LPWSTR curId = NULL;
                        LPWSTR activeId = NULL;
                        pCurDefault->GetId(&curId);
                        pDevice->GetId(&activeId);
                        bool isDeviceChanged = (curId && activeId && wcscmp(curId, activeId) != 0);
                        if (curId) CoTaskMemFree(curId);
                        if (activeId) CoTaskMemFree(activeId);
                        pCurDefault->Release();
                        if (isDeviceChanged) {
                            break; // Thiết bị âm thanh đã chuyển đổi, thoát vòng lặp để capture ngay từ tai nghe mới
                        }
                    }
                }

                // Tiếp tục bơm silence vào render stream để giữ xung nhịp phần cứng WASAPI luôn hoạt động
                if (pSilentRenderService && pSilentRenderClient && silentBufferFrameCount > 0) {
                    UINT32 padding = 0;
                    if (SUCCEEDED(pSilentRenderClient->GetCurrentPadding(&padding))) {
                        UINT32 needed = (silentBufferFrameCount > padding) ? (silentBufferFrameCount - padding) : 0;
                        if (needed > 0) {
                            BYTE* pSilentData = NULL;
                            if (SUCCEEDED(pSilentRenderService->GetBuffer(needed, &pSilentData)) && pSilentData) {
                                pSilentRenderService->ReleaseBuffer(needed, AUDCLNT_BUFFERFLAGS_SILENT);
                            }
                        }
                    }
                }

                UINT32 packetLength = 0;
                HRESULT hrNext = pCaptureClient->GetNextPacketSize(&packetLength);
                if (FAILED(hrNext)) {
                    // Thiết bị có thể bị rút ra hoặc thay đổi cấu hình -> khởi tạo lại
                    break;
                }

                while (packetLength != 0 && isRecording) {
                    BYTE* pData = nullptr;
                    UINT32 numFramesAvailable = 0;
                    DWORD flags = 0;

                    if (SUCCEEDED(pCaptureClient->GetBuffer(&pData, &numFramesAvailable, &flags, NULL, NULL))) {
                        bool isSilent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
                        converter.Process(pData, (int)numFramesAvailable, isSilent, accumPcm);
                        pCaptureClient->ReleaseBuffer(numFramesAvailable);
                    }

                    if (FAILED(pCaptureClient->GetNextPacketSize(&packetLength))) break;
                }

                const size_t TARGET_SAMPLES = TARGET_CHUNK_BYTES / sizeof(int16_t);
                const size_t MAX_CAPTURE_BACKLOG_SAMPLES = TARGET_SAMPLES * 5; // Tối đa 200ms backlog (tránh cắt nhầm do Sleep(5))
                if (accumPcm.size() > MAX_CAPTURE_BACKLOG_SAMPLES) {
                    size_t dropCount = accumPcm.size() - MAX_CAPTURE_BACKLOG_SAMPLES;
                    accumPcm.erase(accumPcm.begin(), accumPcm.begin() + dropCount);
                }
                while (accumPcm.size() >= TARGET_SAMPLES && isRecording) {
                    if (callback) {
                        callback((const char*)accumPcm.data(), (int)TARGET_CHUNK_BYTES);
                    }
                    accumPcm.erase(accumPcm.begin(), accumPcm.begin() + TARGET_SAMPLES);
                }

                Sleep(5);
            }

            // Dọn dẹp tài nguyên
            pCaptureAudioClient->Stop();
            if (pSilentRenderClient) {
                pSilentRenderClient->Stop();
                pSilentRenderClient->Release();
            }
            if (pSilentRenderService) pSilentRenderService->Release();
            CoTaskMemFree(pwfx);
            pCaptureClient->Release();
            pCaptureAudioClient->Release();
            pDevice->Release();
            pEnumerator->Release();
        }

        CoUninitialize();
    }

    bool Start(std::function<void(const char*, int)> onAudioData) {
        if (isRecording) return false;
        
        callback = onAudioData;
        isRecording = true;
        audioThread = std::thread(CaptureLoop);
        return true;
    }

    void Stop() {
        if (!isRecording) return;
        
        isRecording = false;
        if (audioThread.joinable()) {
            audioThread.join();
        }
    }
}
