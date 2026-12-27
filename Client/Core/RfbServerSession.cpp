#include "RfbServerSession.h"
#include "SessionManager.h"
#include "../../Shared/RFB/RfbUpdateRequestTracker.h"
#include "Diagnostics.h"
#include "../Media/ScreenCapture.h"
#include "../System/InputInjector.h"

#include <iostream>
#include <thread>
#include <vector>
#include <chrono>
#include <cstring>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <functional>
#include <cstdio>

namespace {
    std::atomic<bool> g_isRunning(false);
    std::atomic<bool> g_isClientConnected(false);
    RfbUpdateRequestTracker g_updateRequests;
    std::atomic<bool> g_encodingsReceived(false);
    std::atomic<bool> g_forceFull(true);
    std::atomic<bool> g_useTightJpeg(false);

    RfbServer::AuthValidator g_authValidator = nullptr;
    std::mutex g_authValidatorMutex;
    std::atomic<bool> g_allowPlainVnc(false);

    // TigerVNC SConnection State Machine (§7 RFC 6143)
    std::atomic<Rfb::RfbState> g_state(Rfb::RFBSTATE_UNINITIALISED);

    void SetState(Rfb::RfbState newState) {
        Rfb::RfbState oldState = g_state.exchange(newState, std::memory_order_acq_rel);
        if (oldState != newState) {
            std::cout << "[RFB Server State Machine] "
                      << Rfb::RfbStateToString(oldState) << " -> "
                      << Rfb::RfbStateToString(newState) << "\n";
        }
    }

    TcpServer g_server;

    struct PendingFrame {
        std::vector<char> packet;
        double captureEncodeMs = 0.0;
        int rectWidth = 0;
        int rectHeight = 0;
        int screenWidth = 0;
        int screenHeight = 0;
        bool isVideoFrame = false;
    };

    std::mutex g_sendQueueMutex;
    std::condition_variable g_sendQueueCv;
    std::deque<PendingFrame> g_sendQueue;
    std::thread g_acceptThread;
    std::thread g_receiveThread;
    std::thread g_transmitThread;
    std::thread g_sendThread;

    void ClearSendQueue() {
        std::lock_guard<std::mutex> lock(g_sendQueueMutex);
        g_sendQueue.clear();
    }

    void QueueLatestFrame(PendingFrame frame) {
        {
            std::lock_guard<std::mutex> lock(g_sendQueueMutex);
            if (g_sendQueue.size() >= 1) {
                g_sendQueue.pop_front();
                Diagnostics::RecordDroppedFrame();
            }
            g_sendQueue.push_back(std::move(frame));
        }
        g_sendQueueCv.notify_one();
    }

    bool PopPendingFrame(PendingFrame& frame) {
        std::unique_lock<std::mutex> lock(g_sendQueueMutex);
        g_sendQueueCv.wait_for(lock, std::chrono::milliseconds(100), [] {
            return !g_sendQueue.empty() || !g_isRunning || !g_isClientConnected;
        });
        if (g_sendQueue.empty()) return false;
        frame = std::move(g_sendQueue.front());
        g_sendQueue.pop_front();
        return true;
    }

    std::string g_serverName = "PBL4 VNC Server (DirectX 11)";
    int g_listenPort = Rfb::PORT_VNC;

    uint8_t g_prevButtonMask = 0;
    int16_t g_prevMouseX = -1;
    int16_t g_prevMouseY = -1;

    bool PerformHandshake(const std::string& clientIP) {
        // Đặt timeout 5 giây cho toàn bộ pha bắt tay RFB (I-4)
        SOCKET clientSock = g_server.GetClientSocket();
        if (clientSock == INVALID_SOCKET) {
            SetState(Rfb::RFBSTATE_UNINITIALISED);
            return false;
        }
        DWORD handshakeTimeout = 5000;
        setsockopt(clientSock, SOL_SOCKET, SO_RCVTIMEO, (const char*)&handshakeTimeout, sizeof(handshakeTimeout));

        // State: RFBSTATE_PROTOCOL_VERSION (§7.1.1)
        SetState(Rfb::RFBSTATE_PROTOCOL_VERSION);

        // 1. Gửi ProtocolVersion ("RFB 003.008\n", 12 bytes)
        if (!g_server.SendRaw(Rfb::VERSION_3_8_STRING, (int)Rfb::VERSION_STRING_LENGTH)) {
            std::cerr << "[RFB Server] Lỗi gửi ProtocolVersion tới Client!\n";
            SetState(Rfb::RFBSTATE_UNINITIALISED);
            return false;
        }

        // 2. Đọc ProtocolVersion từ Client (12 bytes)
        char clientVer[13] = { 0 };
        if (!g_server.ReceiveExact(clientVer, (int)Rfb::VERSION_STRING_LENGTH)) {
            std::cerr << "[RFB Server] Lỗi đọc ProtocolVersion từ Client!\n";
            SetState(Rfb::RFBSTATE_UNINITIALISED);
            return false;
        }
        std::cout << "[RFB Server] Client kết nối với phiên bản: " << clientVer;

        // State: RFBSTATE_SECURITY_TYPES (§7.1.2)
        SetState(Rfb::RFBSTATE_SECURITY_TYPES);

        // 3. Xác định các Security Types được phép (ưu tiên SECURITY_LANREMOTE_AEAD mã hóa toàn bộ luồng RFB)
        SessionManager::MediaBinding binding;
        bool hasBinding = SessionManager::GetActiveMediaBinding(clientIP, binding);
        bool allowPlain = g_allowPlainVnc.load(std::memory_order_acquire) ||
                          SessionManager::IsAllowPlainVncCompat();

        std::vector<uint8_t> secList;
        if (hasBinding) {
            secList.push_back((uint8_t)Rfb::SECURITY_LANREMOTE_AEAD);
        }
        if (allowPlain || !hasBinding) {
            secList.push_back((uint8_t)Rfb::SECURITY_NONE);
        }
        if (secList.empty()) {
            Crypto::SecureZero(binding.rfbKey, sizeof(binding.rfbKey));
            Crypto::SecureZero(binding.audioKey, sizeof(binding.audioKey));
            Crypto::SecureZero(binding.mediaToken, sizeof(binding.mediaToken));
            SetState(Rfb::RFBSTATE_UNINITIALISED);
            return false;
        }

        std::vector<uint8_t> secMsg(1 + secList.size());
        secMsg[0] = (uint8_t)secList.size();
        std::memcpy(secMsg.data() + 1, secList.data(), secList.size());
        if (!g_server.SendRaw((const char*)secMsg.data(), (int)secMsg.size())) {
            Crypto::SecureZero(binding.rfbKey, sizeof(binding.rfbKey));
            Crypto::SecureZero(binding.audioKey, sizeof(binding.audioKey));
            Crypto::SecureZero(binding.mediaToken, sizeof(binding.mediaToken));
            SetState(Rfb::RFBSTATE_UNINITIALISED);
            return false;
        }

        // 4. Đọc loại bảo mật Client chọn (1 byte)
        uint8_t chosenSec = 0;
        if (!g_server.ReceiveExact((char*)&chosenSec, 1)) {
            Crypto::SecureZero(binding.rfbKey, sizeof(binding.rfbKey));
            Crypto::SecureZero(binding.audioKey, sizeof(binding.audioKey));
            Crypto::SecureZero(binding.mediaToken, sizeof(binding.mediaToken));
            SetState(Rfb::RFBSTATE_UNINITIALISED);
            return false;
        }

        bool allowedChosen = false;
        for (uint8_t t : secList) {
            if (t == chosenSec) {
                allowedChosen = true;
                break;
            }
        }
        if (!allowedChosen) {
            std::cerr << "[RFB Server] Client chọn loại bảo mật không được phép: " << (int)chosenSec << "\n";
            Crypto::SecureZero(binding.rfbKey, sizeof(binding.rfbKey));
            Crypto::SecureZero(binding.audioKey, sizeof(binding.audioKey));
            Crypto::SecureZero(binding.mediaToken, sizeof(binding.mediaToken));
            SetState(Rfb::RFBSTATE_UNINITIALISED);
            return false;
        }

        // State: RFBSTATE_SECURITY (§7.1.3)
        SetState(Rfb::RFBSTATE_SECURITY);

        if (chosenSec == (uint8_t)Rfb::SECURITY_LANREMOTE_AEAD) {
            uint8_t clientBindProof[Crypto::SHA256_DIGEST_SIZE] = {0};
            if (!g_server.ReceiveExact((char*)clientBindProof, sizeof(clientBindProof))) {
                Crypto::SecureZero(binding.rfbKey, sizeof(binding.rfbKey));
                Crypto::SecureZero(binding.audioKey, sizeof(binding.audioKey));
                Crypto::SecureZero(binding.mediaToken, sizeof(binding.mediaToken));
                SetState(Rfb::RFBSTATE_UNINITIALISED);
                return false;
            }

            uint8_t expectedBindProof[Crypto::SHA256_DIGEST_SIZE] = {0};
            Crypto::ComputeRfbBindProof(binding.rfbKey, binding.mediaToken, expectedBindProof);
            bool bindOk = Crypto::ConstantTimeCompare(clientBindProof, expectedBindProof, Crypto::SHA256_DIGEST_SIZE);
            Crypto::SecureZero(expectedBindProof, sizeof(expectedBindProof));

            if (!bindOk || !SessionManager::TryConsumeRfbSlot(clientIP)) {
                uint32_t failResult = htonl(Rfb::SECURITY_RESULT_FAILED);
                g_server.SendRaw((const char*)&failResult, sizeof(failResult));
                SessionManager::LogAuditEvent("RFB_BIND_REJECTED", "ip=" + clientIP + (bindOk ? " reason=duplicate_slot" : " reason=bad_proof"));
                Crypto::SecureZero(binding.rfbKey, sizeof(binding.rfbKey));
                Crypto::SecureZero(binding.audioKey, sizeof(binding.audioKey));
                Crypto::SecureZero(binding.mediaToken, sizeof(binding.mediaToken));
                SetState(Rfb::RFBSTATE_UNINITIALISED);
                return false;
            }

            uint32_t secResult = htonl(Rfb::SECURITY_RESULT_OK);
            if (!g_server.SendRaw((const char*)&secResult, sizeof(secResult))) {
                SessionManager::ReleaseRfbSlot();
                Crypto::SecureZero(binding.rfbKey, sizeof(binding.rfbKey));
                Crypto::SecureZero(binding.audioKey, sizeof(binding.audioKey));
                Crypto::SecureZero(binding.mediaToken, sizeof(binding.mediaToken));
                SetState(Rfb::RFBSTATE_UNINITIALISED);
                return false;
            }

            // Kích hoạt mã hóa ChaCha20-Poly1305 cho TOÀN BỘ lưu lượng RFB tiếp theo (ClientInit, ServerInit, FramebufferUpdate, Input)
            g_server.EnableEncryptedStream(binding.rfbKey, ControlEnvelope::DIR_RFB_C2M, ControlEnvelope::DIR_RFB_M2C);
            Diagnostics::LogEvent("rfb_encryption_enabled", "SECURITY_LANREMOTE_AEAD ChaCha20-Poly1305 active");
            SessionManager::LogAuditEvent("RFB_AEAD_ACTIVE", "ip=" + clientIP);
            Crypto::SecureZero(binding.rfbKey, sizeof(binding.rfbKey));
            Crypto::SecureZero(binding.audioKey, sizeof(binding.audioKey));
            Crypto::SecureZero(binding.mediaToken, sizeof(binding.mediaToken));
        } else {
            // Chế độ tương thích VNC (SECURITY_NONE)
            Crypto::SecureZero(binding.rfbKey, sizeof(binding.rfbKey));
            Crypto::SecureZero(binding.audioKey, sizeof(binding.audioKey));
            Crypto::SecureZero(binding.mediaToken, sizeof(binding.mediaToken));
            uint32_t secResult = htonl(Rfb::SECURITY_RESULT_OK);
            if (!g_server.SendRaw((const char*)&secResult, sizeof(secResult))) {
                SetState(Rfb::RFBSTATE_UNINITIALISED);
                return false;
            }
        }

        // State: RFBSTATE_INITIALISATION (§7.3)
        SetState(Rfb::RFBSTATE_INITIALISATION);

        // 6. Đọc ClientInit (1 byte shared-flag)
        Rfb::RfbClientInit clientInit = { 0 };
        if (!g_server.ReceiveExact((char*)&clientInit, sizeof(clientInit))) {
            SetState(Rfb::RFBSTATE_UNINITIALISED);
            return false;
        }
        std::cout << "[RFB Server] Nhận ClientInit (shared = " << (int)clientInit.sharedFlag << ")\n";

        // 7. Gửi ServerInit (Width, Height, PixelFormat, Name)
        int screenW = GetSystemMetrics(SM_CXSCREEN);
        int screenH = GetSystemMetrics(SM_CYSCREEN);
        if (screenW <= 0 || screenH <= 0) {
            screenW = 1920;
            screenH = 1080;
        }

        Rfb::RfbServerInitHeader sInit = {};
        sInit.framebufferWidth = htons((uint16_t)screenW);
        sInit.framebufferHeight = htons((uint16_t)screenH);

        // Chuẩn định dạng màu BGRX 32-bit tối ưu của Windows & DirectX 11
        sInit.pixelFormat.bitsPerPixel = 32;
        sInit.pixelFormat.depth = 24;
        sInit.pixelFormat.bigEndianFlag = 0; // Little-Endian cho x86 Windows
        sInit.pixelFormat.trueColorFlag = 1;
        sInit.pixelFormat.redMax = htons(255);
        sInit.pixelFormat.greenMax = htons(255);
        sInit.pixelFormat.blueMax = htons(255);
        sInit.pixelFormat.redShift = 16;
        sInit.pixelFormat.greenShift = 8;
        sInit.pixelFormat.blueShift = 0;

        uint32_t nameLen = (uint32_t)g_serverName.size();
        sInit.nameLength = htonl(nameLen);

        std::vector<char> initPayload(sizeof(sInit) + nameLen);
        std::memcpy(initPayload.data(), &sInit, sizeof(sInit));
        std::memcpy(initPayload.data() + sizeof(sInit), g_serverName.data(), nameLen);

        if (!g_server.SendRaw(initPayload.data(), (int)initPayload.size())) {
            std::cerr << "[RFB Server] Lỗi gửi ServerInit!\n";
            SetState(Rfb::RFBSTATE_UNINITIALISED);
            return false;
        }

        // Khôi phục SO_RCVTIMEO = 0 sau khi bắt tay RFB hoàn tất (I-4)
        SOCKET doneSock = g_server.GetClientSocket();
        if (doneSock != INVALID_SOCKET) {
            DWORD zeroTimeout = 0;
            setsockopt(doneSock, SOL_SOCKET, SO_RCVTIMEO, (const char*)&zeroTimeout, sizeof(zeroTimeout));
        }

        // State: RFBSTATE_NORMAL (§7.5 & §7.6)
        SetState(Rfb::RFBSTATE_NORMAL);
        std::cout << "[RFB Server] Bắt tay RFB 3.8 hoàn tất thành công! Sẵn sàng nhận lệnh.\n";
        return true;
    }

    void ProcessPointerEvent(uint8_t buttonMask, int16_t x, int16_t y) {
        // Ánh xạ sang cấu trúc MousePayload của InputInjector
        Protocol::MousePayload mp = { 0, 0, x, y, 0 };

        // 1. Di chuyển chuột tới tọa độ mới TRƯỚC khi bấm/nhả/cuộn (I-6)
        if (x != g_prevMouseX || y != g_prevMouseY) {
            mp.actionType = Protocol::MOUSE_ACTION_MOVE;
            mp.buttonType = Protocol::BUTTON_NONE;
            InputInjector::InjectMouse(mp);
        }

        // 2. Xử lý nút cuộn chuột (Wheel)
        if (buttonMask & Rfb::WHEEL_UP) {
            mp.actionType = Protocol::MOUSE_ACTION_WHEEL;
            mp.wheelDelta = 120;
            InputInjector::InjectMouse(mp);
        } else if (buttonMask & Rfb::WHEEL_DOWN) {
            mp.actionType = Protocol::MOUSE_ACTION_WHEEL;
            mp.wheelDelta = -120;
            InputInjector::InjectMouse(mp);
        }

        // 3. Xử lý click/nhả các nút chuột
        uint8_t changed = buttonMask ^ g_prevButtonMask;

        if (changed & Rfb::BUTTON_LEFT) {
            mp.buttonType = Protocol::BUTTON_LEFT;
            mp.actionType = (buttonMask & Rfb::BUTTON_LEFT) ? Protocol::MOUSE_ACTION_PRESS : Protocol::MOUSE_ACTION_RELEASE;
            InputInjector::InjectMouse(mp);
        }

        if (changed & Rfb::BUTTON_RIGHT) {
            mp.buttonType = Protocol::BUTTON_RIGHT;
            mp.actionType = (buttonMask & Rfb::BUTTON_RIGHT) ? Protocol::MOUSE_ACTION_PRESS : Protocol::MOUSE_ACTION_RELEASE;
            InputInjector::InjectMouse(mp);
        }

        if (changed & Rfb::BUTTON_MIDDLE) {
            mp.buttonType = Protocol::BUTTON_MIDDLE;
            mp.actionType = (buttonMask & Rfb::BUTTON_MIDDLE) ? Protocol::MOUSE_ACTION_PRESS : Protocol::MOUSE_ACTION_RELEASE;
            InputInjector::InjectMouse(mp);
        }

        g_prevButtonMask = buttonMask;
        g_prevMouseX = x;
        g_prevMouseY = y;
    }

    void ReceiveLoop() {
        while (g_isRunning && g_isClientConnected) {
            uint8_t msgType = 0;
            if (!g_server.ReceiveExact((char*)&msgType, 1)) {
                break;
            }

            bool streamOk = true;
            switch (msgType) {
                case Rfb::CLIENT_SET_PIXEL_FORMAT: {
                    char pad[3];
                    Rfb::RfbPixelFormat fmt;
                    if (!g_server.ReceiveExact(pad, 3) || !g_server.ReceiveExact((char*)&fmt, sizeof(fmt))) {
                        streamOk = false;
                    }
                    break;
                }

                case Rfb::CLIENT_SET_ENCODINGS: {
                    uint8_t pad = 0;
                    uint16_t numEnc = 0;
                    if (!g_server.ReceiveExact((char*)&pad, 1) || !g_server.ReceiveExact((char*)&numEnc, 2)) {
                        streamOk = false;
                        break;
                    }
                    numEnc = ntohs(numEnc);
                    std::vector<int32_t> encodings(numEnc);
                    if (numEnc > 0) {
                        if (!g_server.ReceiveExact((char*)encodings.data(), numEnc * sizeof(int32_t))) {
                            streamOk = false;
                            break;
                        }
                    }

                    bool clientSupportsTight = false;
                    for (int32_t enc : encodings) {
                        int32_t hostEnc = (int32_t)ntohl((uint32_t)enc);
                        if (hostEnc == Rfb::ENCODING_TIGHT) {
                            clientSupportsTight = true;
                            break;
                        }
                        if (hostEnc == Rfb::ENCODING_RAW) {
                            clientSupportsTight = false;
                            break;
                        }
                    }
                    g_useTightJpeg.store(clientSupportsTight, std::memory_order_release);
                    g_encodingsReceived.store(true, std::memory_order_release);
                    Diagnostics::LogEvent("rfb_set_encodings", clientSupportsTight ? "Tight JPEG" : "Raw only");
                    std::cout << "[RFB Server] Client Encodings received (Tight JPEG = " 
                              << (clientSupportsTight ? "YES" : "NO") << ")\n";
                    break;
                }

                case Rfb::CLIENT_FRAMEBUFFER_UPDATE_REQUEST: {
                    uint8_t incremental = 0;
                    uint16_t x, y, w, h;
                    if (!g_server.ReceiveExact((char*)&incremental, 1) ||
                        !g_server.ReceiveExact((char*)&x, 2) ||
                        !g_server.ReceiveExact((char*)&y, 2) ||
                        !g_server.ReceiveExact((char*)&w, 2) ||
                        !g_server.ReceiveExact((char*)&h, 2)) {
                        streamOk = false;
                        break;
                    }

                    g_updateRequests.RequestUpdate();
                    if (incremental == 0) {
                        Diagnostics::LogEvent("rfb_full_update_request_received", "Manager requested full framebuffer");
                        g_forceFull.store(true, std::memory_order_release);
                    }
                    break;
                }

                case Rfb::CLIENT_KEY_EVENT: {
                    uint8_t downFlag = 0;
                    uint16_t pad = 0;
                    uint32_t keysym = 0;
                    if (!g_server.ReceiveExact((char*)&downFlag, 1) ||
                        !g_server.ReceiveExact((char*)&pad, 2) ||
                        !g_server.ReceiveExact((char*)&keysym, 4)) {
                        streamOk = false;
                        break;
                    }
                    keysym = ntohl(keysym);
                    if (!SessionManager::IsAllowRemoteControl()) {
                        SessionManager::RecordRejectedInput("key_event");
                        break;
                    }
                    WPARAM vk = KeySymToWinVk(keysym);
                    if (vk != 0) {
                        InputInjector::InjectKeyboard({ (uint32_t)vk, downFlag });
                    }
                    break;
                }

                case Rfb::CLIENT_POINTER_EVENT: {
                    uint8_t btnMask = 0;
                    uint16_t x = 0, y = 0;
                    if (!g_server.ReceiveExact((char*)&btnMask, 1) ||
                        !g_server.ReceiveExact((char*)&x, 2) ||
                        !g_server.ReceiveExact((char*)&y, 2)) {
                        streamOk = false;
                        break;
                    }
                    if (!SessionManager::IsAllowRemoteControl()) {
                        SessionManager::RecordRejectedInput("pointer_event");
                        break;
                    }
                    ProcessPointerEvent(btnMask, (int16_t)ntohs(x), (int16_t)ntohs(y));
                    break;
                }

                case Rfb::CLIENT_CUT_TEXT: {
                    char pad[3];
                    uint32_t len = 0;
                    if (!g_server.ReceiveExact(pad, 3) || !g_server.ReceiveExact((char*)&len, 4)) {
                        streamOk = false;
                        break;
                    }
                    len = ntohl(len);
                    if (len > 1024 * 1024) {
                        streamOk = false;
                        break;
                    }
                    if (len > 0) {
                        std::vector<char> textBuf(len + 1, 0);
                        if (!g_server.ReceiveExact(textBuf.data(), len)) {
                            streamOk = false;
                            break;
                        }
                        // Cập nhật clipboard nếu có
                    }
                    break;
                }

                default:
                    std::cerr << "[RFB Server] Gói tin không nhận diện được (ngắt để tránh lệch luồng): " << (int)msgType << "\n";
                    streamOk = false;
                    break;
            }

            if (!streamOk) {
                break;
            }
        }

        g_isClientConnected.store(false, std::memory_order_release);
        SetState(Rfb::RFBSTATE_UNINITIALISED);
    }

    void SendLoop() {
        PendingFrame pending;
        uint64_t loggedSuccessfulSends = 0;
        while (g_isRunning && g_isClientConnected) {
            if (!PopPendingFrame(pending)) continue;

            const auto sendStart = std::chrono::steady_clock::now();
            if (!g_server.SendRaw(pending.packet.data(), static_cast<int>(pending.packet.size()))) {
                g_isClientConnected.store(false, std::memory_order_release);
                break;
            }
            const double sendMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - sendStart).count();
            if (pending.isVideoFrame) {
                if (++loggedSuccessfulSends <= 3) {
                    Diagnostics::LogEvent("rfb_frame_sent", "video framebuffer update sent successfully");
                }
                Diagnostics::RecordFrame(pending.captureEncodeMs, sendMs, pending.packet.size(),
                                         pending.rectWidth, pending.rectHeight,
                                         pending.screenWidth, pending.screenHeight);
            }
        }
    }

    void TransmitLoop() {
        if (!ScreenCapture::Initialize()) {
            Diagnostics::LogEvent("capture_thread_stopped", "ScreenCapture::Initialize failed");
            return;
        }
        Diagnostics::LogEvent("capture_thread", "started");
        ScreenCapture::ForceFullFrame();

        std::vector<char> frameBuffer;
        frameBuffer.reserve(512 * 1024);
        std::vector<char> rectPayload;
        rectPayload.reserve(512 * 1024);
        int x, y, w, h;
        uint64_t noFrameCount = 0;
        uint64_t noFrameLogTime = GetTickCount64();
        uint64_t loggedProducedFrames = 0;

        auto nextFrameTime = std::chrono::steady_clock::now();

        while (g_isRunning && g_isClientConnected) {
            nextFrameTime += std::chrono::microseconds(1000000 / 30); // Khóa nhịp 30 FPS ổn định lâu dài

            if (g_forceFull.exchange(false, std::memory_order_acq_rel)) {
                ScreenCapture::ForceFullFrame();
            }

            // Chỉ capture khi client đang có framebuffer update request chưa được đáp ứng.
            bool canSend = g_encodingsReceived.load(std::memory_order_acquire) &&
                           g_updateRequests.HasPendingRequest();
            bool producedFrame = false;
            if (canSend) {
                const bool useTight = g_useTightJpeg.load(std::memory_order_acquire);
                const auto captureStart = std::chrono::steady_clock::now();
                if (ScreenCapture::CaptureFrame(frameBuffer, x, y, w, h, useTight)) {
                    producedFrame = true;
                    ++loggedProducedFrames;
                    if (loggedProducedFrames <= 3) {
                        Diagnostics::LogEvent("capture_frame", useTight ? "frame captured and encoded" : "frame captured (raw)");
                    }
                    noFrameCount = 0;
                    const double captureEncodeMs = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - captureStart).count();
                    rectPayload.clear();

                    if (useTight) {
                        // Trích xuất JPEG Data từ frameBuffer (sau VideoDeltaHeader)
                        if (frameBuffer.size() > sizeof(Protocol::VideoDeltaHeader)) {
                            const char* jpegPtr = frameBuffer.data() + sizeof(Protocol::VideoDeltaHeader);
                            size_t jpegLen = frameBuffer.size() - sizeof(Protocol::VideoDeltaHeader);

                            Rfb::BuildTightJpegRectangle(
                                (uint16_t)x, (uint16_t)y, (uint16_t)w, (uint16_t)h,
                                jpegPtr, jpegLen, rectPayload
                            );
                        }
                    } else {
                        // Raw Encoding (RFC 6143 §7.7.1) cho RealVNC Connect Viewer và các client không hỗ trợ Tight
                        int screenW = 0, screenH = 0;
                        const uint32_t* pixels = ScreenCapture::GetCurrentFramePixels(screenW, screenH);
                        if (pixels && screenW > 0 && screenH > 0) {
                            Rfb::BuildRawRectangle(
                                (uint16_t)x, (uint16_t)y, (uint16_t)w, (uint16_t)h,
                                pixels, screenW, rectPayload
                            );
                        }
                    }

                    if (!rectPayload.empty()) {
                        Rfb::RfbFramebufferUpdateHeader updateHdr = Rfb::BuildUpdateHeader(1);
                        PendingFrame pending;
                        pending.packet.reserve(sizeof(updateHdr) + rectPayload.size());
                        const char* uhPtr = reinterpret_cast<const char*>(&updateHdr);
                        pending.packet.insert(pending.packet.end(), uhPtr, uhPtr + sizeof(updateHdr));
                        pending.packet.insert(pending.packet.end(), rectPayload.begin(), rectPayload.end());
                        pending.captureEncodeMs = captureEncodeMs;
                        pending.rectWidth = w;
                        pending.rectHeight = h;
                        pending.isVideoFrame = true;
                        ScreenCapture::GetCurrentFramePixels(pending.screenWidth, pending.screenHeight);
                        QueueLatestFrame(std::move(pending));

                        g_updateRequests.CompleteOneRequest();
                    } else {
                        ++noFrameCount;
                        const uint64_t nowMs = GetTickCount64();
                        if (nowMs - noFrameLogTime >= 1000) {
                            char detail[96] = {};
                            std::snprintf(detail, sizeof(detail), "captured frame but built no RFB payload %llu times in 1s",
                                          static_cast<unsigned long long>(noFrameCount));
                            Diagnostics::LogEvent("rfb_payload_empty", detail);
                            noFrameCount = 0;
                            noFrameLogTime = nowMs;
                        }
                    }
                } else {
                    ++noFrameCount;
                    const uint64_t nowMs = GetTickCount64();
                    if (nowMs - noFrameLogTime >= 1000) {
                        char detail[96] = {};
                        std::snprintf(detail, sizeof(detail), "CaptureFrame returned false %llu times in 1s",
                                      static_cast<unsigned long long>(noFrameCount));
                        Diagnostics::LogEvent("capture_returned_false", detail);
                        noFrameCount = 0;
                        noFrameLogTime = nowMs;
                    }
                    // Keep an incremental request outstanding while the framebuffer is unchanged.
                    // The next captured change will satisfy it; do not synthesize empty updates.
                }
            }

            if (!producedFrame && canSend && ScreenCapture::IsUsingDxgi()) {
                // AcquireNextFrame(16) đã tự chờ DWM sync; bỏ qua giấc ngủ phần bù 33.3ms để tránh
                // hiệu ứng double-sleep (16ms + 17ms) làm tụt FPS xuống một nửa khi timeout 1 nhịp.
                nextFrameTime = std::chrono::steady_clock::now();
            } else {
                // Frame pacer: sleep the bulk of the interval and avoid a CPU-burning spin loop.
                auto now = std::chrono::steady_clock::now();
                if (nextFrameTime > now) {
                    const auto remaining = nextFrameTime - now;
                    if (remaining > std::chrono::milliseconds(1)) {
                        std::this_thread::sleep_for(remaining - std::chrono::milliseconds(1));
                    }
                    // A single short sleep is preferable to continuously yielding for the tail.
                    std::this_thread::sleep_until(nextFrameTime);
                } else {
                    nextFrameTime = now;
                }
            }
        }

        ScreenCapture::Cleanup();
    }

    void AcceptLoop() {
        while (g_isRunning) {
            std::cout << "[RFB Server] Đang lắng nghe kết nối VNC tại cổng " << g_listenPort << "...\n";
            if (!g_server.AcceptConnection(500)) {
                if (!g_isRunning) break;
                continue;
            }

            std::string clientIP = g_server.GetClientIP();
            bool isAuth = false;
            {
                std::lock_guard<std::mutex> lock(g_authValidatorMutex);
                if (g_authValidator) {
                    isAuth = g_authValidator(clientIP);
                } else {
                    isAuth = SessionManager::IsPeerAuthorized(clientIP);
                    if (!isAuth && SessionManager::IsAllowPlainVncCompat()) {
                        isAuth = true;
                        SessionManager::LogAuditEvent("RFB_PLAIN_VNC_COMPAT_CONNECT", "ip=" + clientIP);
                    }
                }
            }

            std::string sessId = SessionManager::GetCurrentSessionId();
            std::string sessTag = sessId.empty() ? "" : ("[" + sessId + "] ");

            if (!isAuth) {
                std::cout << "[RFB Server] " << sessTag << "Tu choi ket noi: peer chua duoc xac thuc qua session 8080 (" << clientIP << ")\n";
                g_server.CloseClient();
                continue;
            }

            std::cout << "[RFB Server] " << sessTag << "Có kết nối mới từ peer hợp lệ (" << clientIP << ")! Tiến hành bắt tay RFB 3.8...\n";
            if (!PerformHandshake(clientIP)) {
                SessionManager::ReleaseRfbSlot();
                g_server.CloseClient();
                continue;
            }

            g_isClientConnected.store(true, std::memory_order_release);
            g_updateRequests.Reset();
            g_forceFull.store(true, std::memory_order_release);
            g_encodingsReceived.store(false, std::memory_order_release);
            g_useTightJpeg.store(false, std::memory_order_release);
            ClearSendQueue();

            g_receiveThread = std::thread(ReceiveLoop);
            g_transmitThread = std::thread(TransmitLoop);
            g_sendThread = std::thread(SendLoop);

            if (g_receiveThread.joinable()) g_receiveThread.join();
            g_isClientConnected.store(false, std::memory_order_release);
            g_sendQueueCv.notify_all();
            if (g_transmitThread.joinable()) g_transmitThread.join();
            if (g_sendThread.joinable()) g_sendThread.join();

            g_isClientConnected.store(false, std::memory_order_release);
            SetState(Rfb::RFBSTATE_UNINITIALISED);
            SessionManager::ReleaseRfbSlot();
            g_server.CloseClient();
            std::cout << "[RFB Server] Client đã ngắt kết nối. Sẵn sàng cho phiên tiếp theo.\n";
        }
    }
} // namespace

namespace RfbServer {

    void SetAuthorizationValidator(AuthValidator validator) {
        std::lock_guard<std::mutex> lock(g_authValidatorMutex);
        g_authValidator = validator;
    }

    void SetAllowPlainVnc(bool allow) {
        g_allowPlainVnc.store(allow, std::memory_order_release);
    }

    bool IsAllowPlainVnc() {
        return g_allowPlainVnc.load(std::memory_order_acquire);
    }

    void DisconnectClient() {
        g_isClientConnected.store(false, std::memory_order_release);
        g_server.CloseClient();
    }

    bool IsClientConnected() {
        return g_isClientConnected.load(std::memory_order_acquire);
    }

    bool Start(int port, const std::string& serverName) {
        if (g_isRunning) return true;

        g_listenPort = port;
        g_serverName = serverName;
        g_isRunning.store(true, std::memory_order_release);

        if (!g_server.Start(g_listenPort)) {
            std::cerr << "[RFB Server] Không thể mở cổng lắng nghe " << g_listenPort << "!\n";
            g_isRunning.store(false, std::memory_order_release);
            return false;
        }

        g_acceptThread = std::thread(AcceptLoop);
        return true;
    }

    void Stop() {
        if (!g_isRunning) return;

        g_isRunning.store(false, std::memory_order_release);
        g_isClientConnected.store(false, std::memory_order_release);
        g_sendQueueCv.notify_all();
        SetState(Rfb::RFBSTATE_UNINITIALISED);

        g_server.Close();

        if (g_acceptThread.joinable()) g_acceptThread.join();
        if (g_receiveThread.joinable()) g_receiveThread.join();
        if (g_transmitThread.joinable()) g_transmitThread.join();
        if (g_sendThread.joinable()) g_sendThread.join();
        ScreenCapture::Shutdown();
        ClearSendQueue();
    }

    Rfb::RfbState GetState() {
        return g_state.load(std::memory_order_relaxed);
    }

} // namespace RfbServer
