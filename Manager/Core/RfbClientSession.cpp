#include "RfbClientSession.h"
#include "../UI/RemoteWindow.h"
#include "../../Shared/RFB/RfbTightDecoder.h"

#include <iostream>
#include <thread>
#include <vector>
#include <chrono>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <unordered_map>

namespace {
    std::atomic<bool> g_isConnected(false);
    std::atomic<bool> g_shouldStop(false);

    TcpClient g_client;
    std::thread g_workerThread;
    std::thread g_decodeThread;

    struct PendingRect {
        enum class Kind { Jpeg, Raw, Solid } kind = Kind::Jpeg;
        Protocol::VideoDeltaHeader delta = {};
        std::vector<char> data;
        uint32_t solidColor = 0;
    };

    struct PendingUpdate {
        std::vector<PendingRect> rects;
        uint64_t receivedAtMs = 0;
    };

    std::mutex g_decodeQueueMutex;
    std::condition_variable g_decodeQueueCv;
    std::deque<PendingUpdate> g_decodeQueue;
    std::ofstream g_videoLog;
    std::mutex g_videoLogMutex;
    uint64_t g_decodeWindowStart = 0;
    uint64_t g_decodeFrames = 0;
    double g_decodeLatencyMs = 0.0;
    uint64_t g_decodeDropped = 0;
    std::unordered_map<std::string, uint64_t> g_videoEventCounts;
    std::mutex g_disconnectCbMutex;
    RfbClient::DisconnectCallback g_disconnectCallback;

    void LogVideoEvent(const char* stage, const std::string& detail) {
        std::lock_guard<std::mutex> lock(g_videoLogMutex);
        if (!g_videoLog.is_open() || !stage) return;
        uint64_t& eventCount = g_videoEventCounts[stage];
        if (++eventCount > 3) return; // Keep per-frame logging overhead bounded.
        g_videoLog << "event_ms=" << GetTickCount64() << " stage=" << stage
                   << " detail=\"" << detail << "\"\n";
        g_videoLog.flush();
    }

    void RecordDecodeMetrics(uint64_t receivedAtMs) {
        const uint64_t now = GetTickCount64();
        std::lock_guard<std::mutex> lock(g_videoLogMutex);
        ++g_decodeFrames;
        g_decodeLatencyMs += static_cast<double>(now - receivedAtMs);
        if (g_decodeWindowStart == 0) g_decodeWindowStart = now;
        if (now - g_decodeWindowStart >= 1000 && g_videoLog.is_open()) {
            const double seconds = static_cast<double>(now - g_decodeWindowStart) / 1000.0;
            g_videoLog << "decode_fps=" << (static_cast<double>(g_decodeFrames) / seconds)
                       << " receive_to_decode_ms=" << (g_decodeFrames ? g_decodeLatencyMs / g_decodeFrames : 0.0)
                       << " queue_dropped=" << g_decodeDropped << "\n";
            g_videoLog.flush();
            g_decodeFrames = 0;
            g_decodeLatencyMs = 0.0;
            g_decodeDropped = 0;
            g_decodeWindowStart = now;
        }
    }

    void ClearDecodeQueue() {
        std::lock_guard<std::mutex> lock(g_decodeQueueMutex);
        g_decodeQueue.clear();
    }

    void QueueLatestUpdate(PendingUpdate update) {
        {
            std::lock_guard<std::mutex> lock(g_decodeQueueMutex);
            if (g_decodeQueue.size() >= 1) {
                g_decodeQueue.pop_front();
                std::lock_guard<std::mutex> metricsLock(g_videoLogMutex);
                ++g_decodeDropped;
            }
            g_decodeQueue.push_back(std::move(update));
        }
        g_decodeQueueCv.notify_one();
    }

    bool PopUpdate(PendingUpdate& update) {
        std::unique_lock<std::mutex> lock(g_decodeQueueMutex);
        g_decodeQueueCv.wait_for(lock, std::chrono::milliseconds(100), [] {
            return !g_decodeQueue.empty() || !g_isConnected || g_shouldStop;
        });
        if (g_decodeQueue.empty()) return false;
        update = std::move(g_decodeQueue.front());
        g_decodeQueue.pop_front();
        return true;
    }

    void DecodeLoop() {
        PendingUpdate update;
        while (g_isConnected && !g_shouldStop) {
            if (!PopUpdate(update)) continue;
            for (const PendingRect& rect : update.rects) {
                if (rect.kind == PendingRect::Kind::Jpeg) {
                    RemoteWindow::UpdateFrame(rect.delta, rect.data.data(), static_cast<int>(rect.data.size()));
                } else if (rect.kind == PendingRect::Kind::Raw) {
                    RemoteWindow::UpdateRawFrame(rect.delta.x, rect.delta.y, rect.delta.width, rect.delta.height,
                                                 reinterpret_cast<const uint32_t*>(rect.data.data()), false);
                } else {
                    std::vector<uint32_t> fill(static_cast<size_t>(rect.delta.width) * rect.delta.height, rect.solidColor);
                    RemoteWindow::UpdateRawFrame(rect.delta.x, rect.delta.y, rect.delta.width, rect.delta.height,
                                                 fill.data(), false);
                }
            }
            if (!update.rects.empty()) {
                RemoteWindow::PresentFrame();
                LogVideoEvent("frame_presented", "decoded framebuffer update presented");
            } else {
                LogVideoEvent("empty_update_decoded", "update contained no supported rectangles");
            }
            RecordDecodeMetrics(update.receivedAtMs);
            update.rects.clear();
        }
    }

    int g_serverWidth = 1920;
    int g_serverHeight = 1080;
    std::string g_serverDesktopName = "Remote VNC Desktop";

    // TigerVNC CConnection State Machine (§7 RFC 6143)
    std::atomic<Rfb::RfbState> g_state(Rfb::RFBSTATE_UNINITIALISED);

    // Chế độ tương thích VNC (Tight JPEG/zlib + Raw fallback) cho TightVNC / TigerVNC / UltraVNC
    std::atomic<bool> g_compatibilityMode(false);
    std::mutex g_mediaKeyMutex;
    uint8_t g_rfbKey[Crypto::KEY_SIZE] = {0};
    uint8_t g_mediaToken[Crypto::KEY_SIZE] = {0};
    bool g_hasMediaKey = false;

    bool ReadCompactLength(TcpClient& client, uint32_t& outLen) {
        uint8_t b1 = 0;
        if (!client.ReceiveExact(reinterpret_cast<char*>(&b1), 1)) return false;
        uint32_t len = b1 & 0x7Fu;
        if (b1 & 0x80u) {
            uint8_t b2 = 0;
            if (!client.ReceiveExact(reinterpret_cast<char*>(&b2), 1)) return false;
            len |= static_cast<uint32_t>(b2 & 0x7Fu) << 7;
            if (b2 & 0x80u) {
                uint8_t b3 = 0;
                if (!client.ReceiveExact(reinterpret_cast<char*>(&b3), 1)) return false;
                len |= static_cast<uint32_t>(b3) << 14;
            }
        }
        outLen = len;
        return true;
    }

    void SetState(Rfb::RfbState newState) {
        g_state.store(newState, std::memory_order_release);
    }

    bool PerformClientHandshake(std::string& outError) {
        // State: RFBSTATE_PROTOCOL_VERSION (§7.1.1)
        SetState(Rfb::RFBSTATE_PROTOCOL_VERSION);

        // 1. Nhận ProtocolVersion từ Server (12 bytes)
        char serverVer[13] = { 0 };
        if (!g_client.ReceiveExact(serverVer, (int)Rfb::VERSION_STRING_LENGTH)) {
            outError = "Không thể nhận chuỗi phiên bản ProtocolVersion từ VNC Server!";
            SetState(Rfb::RFBSTATE_UNINITIALISED);
            return false;
        }

        // 2. Gửi lại ProtocolVersion chuẩn RFB 003.008\n
        if (!g_client.SendRaw(Rfb::VERSION_3_8_STRING, (int)Rfb::VERSION_STRING_LENGTH)) {
            outError = "Không thể gửi phản hồi ProtocolVersion tới VNC Server!";
            SetState(Rfb::RFBSTATE_UNINITIALISED);
            return false;
        }

        // State: RFBSTATE_SECURITY_TYPES (§7.1.2)
        SetState(Rfb::RFBSTATE_SECURITY_TYPES);

        // 3. Nhận danh sách loại bảo mật (Security Types)
        uint8_t numSecTypes = 0;
        if (!g_client.ReceiveExact((char*)&numSecTypes, 1)) {
            outError = "Không thể nhận số lượng Security Types từ Server!";
            SetState(Rfb::RFBSTATE_UNINITIALISED);
            return false;
        }

        if (numSecTypes == 0) {
            // Lỗi kết nối bị từ chối từ Server (kèm chuỗi lý do)
            uint32_t reasonLen = 0;
            g_client.ReceiveExact((char*)&reasonLen, 4);
            reasonLen = ntohl(reasonLen);
            std::string reason = "Bị từ chối kết nối";
            if (reasonLen > 0 && reasonLen < 1024) {
                std::vector<char> rBuf(reasonLen + 1, 0);
                g_client.ReceiveExact(rBuf.data(), reasonLen);
                reason = rBuf.data();
            }
            outError = "VNC Server từ chối kết nối: " + reason;
            SetState(Rfb::RFBSTATE_UNINITIALISED);
            return false;
        }

        std::vector<uint8_t> secList(numSecTypes);
        if (!g_client.ReceiveExact((char*)secList.data(), numSecTypes)) {
            outError = "Lỗi đọc danh sách Security Types từ Server!";
            SetState(Rfb::RFBSTATE_UNINITIALISED);
            return false;
        }

        // Kiểm tra & đàm phán Security Type (ưu tiên SECURITY_LANREMOTE_AEAD khi có khóa phiên 8080)
        uint8_t rfbKeyCopy[Crypto::KEY_SIZE] = {0};
        uint8_t mediaTokCopy[Crypto::KEY_SIZE] = {0};
        bool useAead = false;
        if (!g_compatibilityMode.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lock(g_mediaKeyMutex);
            if (g_hasMediaKey) {
                std::memcpy(rfbKeyCopy, g_rfbKey, Crypto::KEY_SIZE);
                std::memcpy(mediaTokCopy, g_mediaToken, Crypto::KEY_SIZE);
                useAead = true;
            }
        }

        if (useAead) {
            bool hasAead = false;
            for (uint8_t st : secList) {
                if (st == (uint8_t)Rfb::SECURITY_LANREMOTE_AEAD) {
                    hasAead = true;
                    break;
                }
            }
            if (!hasAead) {
                Crypto::SecureZero(rfbKeyCopy, sizeof(rfbKeyCopy));
                Crypto::SecureZero(mediaTokCopy, sizeof(mediaTokCopy));
                outError = "Máy Client không hỗ trợ kênh RFB mã hóa (SECURITY_LANREMOTE_AEAD)! Đã chặn kết nối để chống hạ cấp bảo mật.";
                SetState(Rfb::RFBSTATE_UNINITIALISED);
                return false;
            }

            uint8_t chosenSec = (uint8_t)Rfb::SECURITY_LANREMOTE_AEAD;
            if (!g_client.SendRaw((const char*)&chosenSec, 1)) {
                Crypto::SecureZero(rfbKeyCopy, sizeof(rfbKeyCopy));
                Crypto::SecureZero(mediaTokCopy, sizeof(mediaTokCopy));
                outError = "Lỗi gửi lựa chọn SECURITY_LANREMOTE_AEAD!";
                SetState(Rfb::RFBSTATE_UNINITIALISED);
                return false;
            }

            uint8_t bindProof[Crypto::SHA256_DIGEST_SIZE] = {0};
            Crypto::ComputeRfbBindProof(rfbKeyCopy, mediaTokCopy, bindProof);
            bool sentProof = g_client.SendRaw((const char*)bindProof, sizeof(bindProof));
            Crypto::SecureZero(bindProof, sizeof(bindProof));
            Crypto::SecureZero(mediaTokCopy, sizeof(mediaTokCopy));
            if (!sentProof) {
                Crypto::SecureZero(rfbKeyCopy, sizeof(rfbKeyCopy));
                outError = "Lỗi gửi bằng chứng liên kết phiên RFB!";
                SetState(Rfb::RFBSTATE_UNINITIALISED);
                return false;
            }
        } else {
            bool hasNone = false;
            for (uint8_t st : secList) {
                if (st == (uint8_t)Rfb::SECURITY_NONE) {
                    hasNone = true;
                    break;
                }
            }

            if (!hasNone) {
                outError = "VNC Server (ví dụ TigerVNC) đang yêu cầu mật khẩu bảo mật (VncAuth / VeNCrypt)!\n\n"
                           "Để kết nối thành công với Manager:\n"
                           "1. Mở cấu hình TigerVNC Server -> Options -> Security.\n"
                           "2. Chọn kiểu bảo mật là 'None' (hoặc tham số SecurityTypes=None).\n"
                           "3. Thử kết nối lại.";
                SetState(Rfb::RFBSTATE_UNINITIALISED);
                return false;
            }

            uint8_t chosenSec = (uint8_t)Rfb::SECURITY_NONE;
            if (!g_client.SendRaw((const char*)&chosenSec, 1)) {
                outError = "Lỗi gửi loại bảo mật được chọn!";
                SetState(Rfb::RFBSTATE_UNINITIALISED);
                return false;
            }
        }

        // State: RFBSTATE_SECURITY (§7.1.3)
        SetState(Rfb::RFBSTATE_SECURITY);

        // 4. Nhận SecurityResult (4 bytes Big-Endian: 0 = OK)
        uint32_t secResult = 0;
        if (!g_client.ReceiveExact((char*)&secResult, 4)) {
            Crypto::SecureZero(rfbKeyCopy, sizeof(rfbKeyCopy));
            outError = "Lỗi nhận kết quả xác thực SecurityResult từ Server!";
            SetState(Rfb::RFBSTATE_UNINITIALISED);
            return false;
        }
        secResult = ntohl(secResult);
        if (secResult != Rfb::SECURITY_RESULT_OK) {
            Crypto::SecureZero(rfbKeyCopy, sizeof(rfbKeyCopy));
            uint32_t reasonLen = 0;
            std::string reason = "";
            if (g_client.ReceiveExact((char*)&reasonLen, 4)) {
                reasonLen = ntohl(reasonLen);
                if (reasonLen > 0 && reasonLen < 1024) {
                    std::vector<char> rBuf(reasonLen + 1, 0);
                    g_client.ReceiveExact(rBuf.data(), reasonLen);
                    reason = ": " + std::string(rBuf.data());
                }
            }
            outError = "Xác thực VNC thất bại (SecurityResult != 0)" + reason;
            SetState(Rfb::RFBSTATE_UNINITIALISED);
            return false;
        }

        if (useAead) {
            g_client.EnableEncryptedStream(rfbKeyCopy, ControlEnvelope::DIR_RFB_M2C, ControlEnvelope::DIR_RFB_C2M);
            Crypto::SecureZero(rfbKeyCopy, sizeof(rfbKeyCopy));
            LogVideoEvent("rfb_encryption_enabled", "SECURITY_LANREMOTE_AEAD ChaCha20-Poly1305 active");
        }

        // State: RFBSTATE_INITIALISATION (§7.3)
        SetState(Rfb::RFBSTATE_INITIALISATION);

        // 5. Gửi ClientInit (1 byte shared-flag = 1)
        Rfb::RfbClientInit cInit;
        cInit.sharedFlag = 1;
        if (!g_client.SendRaw((const char*)&cInit, sizeof(cInit))) {
            outError = "Lỗi gửi ClientInit!";
            SetState(Rfb::RFBSTATE_UNINITIALISED);
            return false;
        }

        // 6. Nhận ServerInit Header (24 bytes)
        Rfb::RfbServerInitHeader sInit;
        if (!g_client.ReceiveExact((char*)&sInit, sizeof(sInit))) {
            outError = "Lỗi nhận ServerInit Header từ Server!";
            SetState(Rfb::RFBSTATE_UNINITIALISED);
            return false;
        }

        g_serverWidth = (int)ntohs(sInit.framebufferWidth);
        g_serverHeight = (int)ntohs(sInit.framebufferHeight);
        uint32_t nameLen = ntohl(sInit.nameLength);

        if (nameLen > 2048) {
            outError = "ServerInit nameLength vượt ngưỡng an toàn (> 2048 bytes)!";
            SetState(Rfb::RFBSTATE_UNINITIALISED);
            return false;
        }

        if (nameLen > 0) {
            std::vector<char> nameBuf(nameLen + 1, 0);
            if (!g_client.ReceiveExact(nameBuf.data(), (int)nameLen)) {
                outError = "Lỗi nhận tên máy chủ trong ServerInit!";
                SetState(Rfb::RFBSTATE_UNINITIALISED);
                return false;
            }
            g_serverDesktopName = nameBuf.data();
        }

        // 6b. Gửi SetPixelFormat chuẩn 32bpp BGRX (depth 24) để đảm bảo Tight TPIXEL = 3 byte RGB và Raw = 4 byte BGRX
        Rfb::RfbSetPixelFormatMsg pfMsg = {};
        pfMsg.messageType = Rfb::CLIENT_SET_PIXEL_FORMAT;
        pfMsg.format.bitsPerPixel = 32;
        pfMsg.format.depth = 24;
        pfMsg.format.bigEndianFlag = 0;
        pfMsg.format.trueColorFlag = 1;
        pfMsg.format.redMax = htons(255);
        pfMsg.format.greenMax = htons(255);
        pfMsg.format.blueMax = htons(255);
        pfMsg.format.redShift = 16;
        pfMsg.format.greenShift = 8;
        pfMsg.format.blueShift = 0;

        if (!g_client.SendRaw(reinterpret_cast<const char*>(&pfMsg), static_cast<int>(sizeof(pfMsg)))) {
            outError = "Lỗi gửi SetPixelFormat!";
            SetState(Rfb::RFBSTATE_UNINITIALISED);
            return false;
        }

        // 7. Gửi SetEncodings (Tight JPEG + zlib + Raw fallback + DesktopSize cho cả chế độ thường và tương thích)
        std::vector<int32_t> encodings;
        encodings.push_back((int32_t)htonl((uint32_t)Rfb::ENCODING_TIGHT));
        encodings.push_back((int32_t)htonl((uint32_t)(Rfb::ENCODING_JPEG_QUALITY_0 + 6)));
        encodings.push_back((int32_t)htonl((uint32_t)(Rfb::ENCODING_COMPRESS_LEVEL_0 + 2)));
        encodings.push_back((int32_t)htonl((uint32_t)Rfb::ENCODING_RAW));
        encodings.push_back((int32_t)htonl((uint32_t)Rfb::ENCODING_DESKTOP_SIZE));

        uint16_t numEnc = (uint16_t)encodings.size();
        Rfb::RfbSetEncodingsHeader encHdr;
        encHdr.messageType = Rfb::CLIENT_SET_ENCODINGS;
        encHdr.padding = 0;
        encHdr.numEncodings = htons(numEnc);

        std::vector<char> encPacket(sizeof(encHdr) + encodings.size() * sizeof(int32_t));
        std::memcpy(encPacket.data(), &encHdr, sizeof(encHdr));
        std::memcpy(encPacket.data() + sizeof(encHdr), encodings.data(), encodings.size() * sizeof(int32_t));

        if (!g_client.SendRaw(encPacket.data(), (int)encPacket.size())) {
            outError = "Lỗi gửi SetEncodings!";
            SetState(Rfb::RFBSTATE_UNINITIALISED);
            return false;
        }

        // State: RFBSTATE_NORMAL (§7.5 & §7.6)
        SetState(Rfb::RFBSTATE_NORMAL);
        return true;
    }

    void WorkerLoop() {
        struct WorkerDisconnectGuard {
            ~WorkerDisconnectGuard() {
                if (!g_shouldStop.load(std::memory_order_acquire)) {
                    g_isConnected.store(false, std::memory_order_release);
                    RfbClient::DisconnectCallback cb;
                    {
                        std::lock_guard<std::mutex> lock(g_disconnectCbMutex);
                        cb = g_disconnectCallback;
                    }
                    if (cb) {
                        cb("Kênh hình ảnh RFB (Port 5900) bị ngắt kết nối.");
                    }
                }
            }
        } disconnectGuard;

        Rfb::TightDecoder tightDecoder;
        std::vector<uint8_t> tightCompBuf;
        std::vector<uint8_t> tightUncompBuf;
        std::vector<char> jpegBuf;
        jpegBuf.reserve(512 * 1024);

        while (g_isConnected && !g_shouldStop) {
            uint8_t msgType = 0;
            if (!g_client.ReceiveExact((char*)&msgType, 1)) {
                LogVideoEvent("rfb_receive_stopped", "socket closed or failed while waiting for server message");
                break;
            }

            switch (msgType) {
                case Rfb::SERVER_FRAMEBUFFER_UPDATE: {
                    PendingUpdate update;
                    update.receivedAtMs = GetTickCount64();
                    uint8_t pad = 0;
                    uint16_t numRects = 0;
                    if (!g_client.ReceiveExact((char*)&pad, 1) || !g_client.ReceiveExact((char*)&numRects, 2)) {
                        return;
                    }
                    numRects = ntohs(numRects);
                    LogVideoEvent("framebuffer_update_received", "rect_count=" + std::to_string(numRects));

                    for (uint16_t i = 0; i < numRects; ++i) {
                        Rfb::RfbRectangleHeader rectHdr;
                        if (!g_client.ReceiveExact((char*)&rectHdr, sizeof(rectHdr))) {
                            return;
                        }

                        uint16_t rx = ntohs(rectHdr.x);
                        uint16_t ry = ntohs(rectHdr.y);
                        uint16_t rw = ntohs(rectHdr.width);
                        uint16_t rh = ntohs(rectHdr.height);
                        int32_t enc = (int32_t)ntohl((uint32_t)rectHdr.encodingType);
                        LogVideoEvent("framebuffer_rectangle",
                                      "encoding=" + std::to_string(enc) + " x=" + std::to_string(rx) +
                                      " y=" + std::to_string(ry) + " w=" + std::to_string(rw) +
                                      " h=" + std::to_string(rh));

                        if (enc == Rfb::ENCODING_DESKTOP_SIZE) {
                            // Cập nhật lại kích thước desktop nếu server thay đổi độ phân giải
                            g_serverWidth = (int)rw;
                            g_serverHeight = (int)rh;
                        } else if (enc == Rfb::ENCODING_TIGHT) {
                            // Đọc 1 byte Compression Control và áp dụng reset mask (bits 0..3) TRƯỚC khi xử lý sub-encoding
                            uint8_t compCtrl = 0;
                            if (!g_client.ReceiveExact((char*)&compCtrl, 1)) return;
                            if (!tightDecoder.ApplyResetMask(compCtrl)) return;

                            if (rw == 0 || rh == 0 || (uint32_t)rx + rw > 16384 || (uint32_t)ry + rh > 16384 ||
                                (uint64_t)rw * rh * 4 > 64ULL * 1024 * 1024) {
                                return;
                            }

                            const uint8_t subEnc = compCtrl & 0xF0u;
                            if (subEnc == 0x80u) {
                                // Tight Solid Fill Rectangle (3 bytes RGB)
                                uint8_t rgb[3] = {0};
                                if (!g_client.ReceiveExact((char*)rgb, 3)) return;
                                PendingRect rect;
                                rect.kind = PendingRect::Kind::Solid;
                                rect.delta = { (int32_t)rx, (int32_t)ry, (int32_t)rw, (int32_t)rh };
                                rect.solidColor = Rfb::TightDecoder::RgbToBgra32(rgb[0], rgb[1], rgb[2]);
                                update.rects.push_back(std::move(rect));
                            } else if (subEnc == 0x90u) {
                                // Tight JPEG
                                uint32_t jpegLen = 0;
                                if (!ReadCompactLength(g_client, jpegLen)) return;
                                if (jpegLen > 0 && jpegLen <= 32 * 1024 * 1024) {
                                    jpegBuf.resize(jpegLen);
                                    if (!g_client.ReceiveExact(jpegBuf.data(), (int)jpegLen)) return;

                                    PendingRect rect;
                                    rect.kind = PendingRect::Kind::Jpeg;
                                    rect.delta = { (int32_t)rx, (int32_t)ry, (int32_t)rw, (int32_t)rh };
                                    rect.data.assign(jpegBuf.begin(), jpegBuf.begin() + jpegLen);
                                    update.rects.push_back(std::move(rect));
                                } else {
                                    return;
                                }
                            } else if ((compCtrl & 0x80u) == 0) {
                                // Tight BasicCompression (Copy / Palette / Gradient + 4 persistent zlib streams)
                                const int streamId = (compCtrl >> 4) & 0x03;
                                uint8_t filterId = Rfb::TIGHT_FILTER_COPY;
                                if (compCtrl & 0x40u) {
                                    if (!g_client.ReceiveExact((char*)&filterId, 1)) return;
                                }

                                size_t uncompressedBytes = 0;
                                int numColors = 0;
                                uint32_t palette[256] = {};

                                if (filterId == Rfb::TIGHT_FILTER_COPY || filterId == Rfb::TIGHT_FILTER_GRADIENT) {
                                    uncompressedBytes = static_cast<size_t>(rw) * rh * 3;
                                } else if (filterId == Rfb::TIGHT_FILTER_PALETTE) {
                                    uint8_t palMinus1 = 0;
                                    if (!g_client.ReceiveExact((char*)&palMinus1, 1)) return;
                                    numColors = static_cast<int>(palMinus1) + 1;
                                    uint8_t palRgb[256 * 3] = {};
                                    if (!g_client.ReceiveExact((char*)palRgb, numColors * 3)) return;
                                    for (int c = 0; c < numColors; ++c) {
                                        palette[c] = Rfb::TightDecoder::RgbToBgra32(
                                            palRgb[c * 3], palRgb[c * 3 + 1], palRgb[c * 3 + 2]);
                                    }
                                    uncompressedBytes = (numColors <= 2)
                                        ? (static_cast<size_t>((rw + 7) / 8) * rh)
                                        : (static_cast<size_t>(rw) * rh);
                                } else {
                                    return;
                                }

                                tightUncompBuf.resize(uncompressedBytes);
                                if (uncompressedBytes < Rfb::TIGHT_MIN_TO_COMPRESS) {
                                    if (!g_client.ReceiveExact((char*)tightUncompBuf.data(), static_cast<int>(uncompressedBytes))) {
                                        return;
                                    }
                                } else {
                                    uint32_t compLen = 0;
                                    if (!ReadCompactLength(g_client, compLen)) return;
                                    if (compLen == 0 || compLen > 32 * 1024 * 1024) return;
                                    tightCompBuf.resize(compLen);
                                    if (!g_client.ReceiveExact((char*)tightCompBuf.data(), static_cast<int>(compLen))) {
                                        return;
                                    }
                                    if (!tightDecoder.InflateStream(streamId, tightCompBuf.data(), compLen,
                                                                    tightUncompBuf.data(), uncompressedBytes)) {
                                        return;
                                    }
                                }

                                std::vector<char> rawPixels(static_cast<size_t>(rw) * rh * 4);
                                uint32_t* dst = reinterpret_cast<uint32_t*>(rawPixels.data());
                                bool decodeOk = false;
                                if (filterId == Rfb::TIGHT_FILTER_COPY) {
                                    decodeOk = Rfb::TightDecoder::DecodeCopy24(tightUncompBuf.data(), uncompressedBytes, rw, rh, dst);
                                } else if (filterId == Rfb::TIGHT_FILTER_PALETTE) {
                                    decodeOk = Rfb::TightDecoder::DecodePalette24(tightUncompBuf.data(), uncompressedBytes, palette, numColors, rw, rh, dst);
                                } else if (filterId == Rfb::TIGHT_FILTER_GRADIENT) {
                                    decodeOk = Rfb::TightDecoder::DecodeGradient24(tightUncompBuf.data(), uncompressedBytes, rw, rh, dst);
                                }
                                if (!decodeOk) return;

                                PendingRect rect;
                                rect.kind = PendingRect::Kind::Raw;
                                rect.delta = { (int32_t)rx, (int32_t)ry, (int32_t)rw, (int32_t)rh };
                                rect.data = std::move(rawPixels);
                                update.rects.push_back(std::move(rect));
                            } else {
                                // Sub-encoding Tight không được hỗ trợ
                                return;
                            }
                        } else if (enc == Rfb::ENCODING_RAW) {
                            if (rw == 0 || rh == 0 || (uint32_t)rx + rw > 16384 || (uint32_t)ry + rh > 16384 ||
                                (uint64_t)rw * rh * 4 > 64ULL * 1024 * 1024) {
                                return;
                            }
                            size_t rawBytes = (size_t)rw * rh * 4;
                            std::vector<char> rawPixels(rawBytes);
                            if (!g_client.ReceiveExact(rawPixels.data(), (int)rawBytes)) return;

                            PendingRect rect;
                            rect.kind = PendingRect::Kind::Raw;
                            rect.delta = { (int32_t)rx, (int32_t)ry, (int32_t)rw, (int32_t)rh };
                            rect.data = std::move(rawPixels);
                            update.rects.push_back(std::move(rect));
                        }
                    }

                    // Queue giới hạn 1 frame: ưu tiên frame mới nhất để tránh tích lũy độ trễ.
                    const size_t queuedRectCount = update.rects.size();
                    QueueLatestUpdate(std::move(update));
                    LogVideoEvent("framebuffer_update_queued", "rect_count=" + std::to_string(queuedRectCount));

                    // Tiếp tục gửi FramebufferUpdateRequest để yêu cầu frame tiếp theo.
                    RfbClient::RequestUpdate(true);
                    break;
                }

                case Rfb::SERVER_CUT_TEXT: {
                    char pad[3];
                    uint32_t len = 0;
                    if (!g_client.ReceiveExact(pad, 3) || !g_client.ReceiveExact((char*)&len, 4)) {
                        return;
                    }
                    len = ntohl(len);
                    if (len > 1024 * 1024) {
                        return;
                    }
                    if (len > 0) {
                        std::vector<char> textBuf(len + 1, 0);
                        if (!g_client.ReceiveExact(textBuf.data(), (int)len)) {
                            return;
                        }
                    }
                    break;
                }

                case Rfb::SERVER_BELL:
                    MessageBeep(MB_OK);
                    break;

                default:
                    return;
            }
        }
    }
} // namespace

namespace RfbClient {

    bool Connect(const std::string& ip, int port, std::string& outError) {
        Disconnect();

        if (!g_client.Connect(ip, port)) {
            outError = "Không thể kết nối tới VNC Server tại " + ip + ":" + std::to_string(port) + "!\n"
                       "Vui lòng đảm bảo Client đang chạy trên máy đích và cổng 5900 không bị chặn.";
            return false;
        }

        if (!PerformClientHandshake(outError)) {
            g_client.Close();
            return false;
        }

        g_isConnected.store(true, std::memory_order_release);
        g_shouldStop.store(false, std::memory_order_release);

        return true;
    }

    void Start() {
        if (!g_isConnected.load(std::memory_order_relaxed)) return;
        if (g_workerThread.joinable()) return;

        g_shouldStop.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(g_videoLogMutex);
            g_videoLog.open("Manager_video_diagnostic.log", std::ios::out | std::ios::trunc);
            g_decodeWindowStart = GetTickCount64();
            g_decodeFrames = 0;
            g_decodeLatencyMs = 0.0;
            g_decodeDropped = 0;
            g_videoEventCounts.clear();
        }
        LogVideoEvent("rfb_decode_started", "worker and decoder threads starting; initial full update requested");
        ClearDecodeQueue();
        g_workerThread = std::thread(WorkerLoop);
        g_decodeThread = std::thread(DecodeLoop);

        // Yêu cầu khung hình đầy đủ (non-incremental = false) ngay khi RemoteWindow đã sẵn sàng
        RequestUpdate(false);
        // Gối đầu thêm 1 request incremental để duy trì pipeline 2-frame khi mạng có độ trễ
        if (!g_compatibilityMode.load(std::memory_order_acquire)) {
            RequestUpdate(true);
        }
    }

    void Disconnect() {
        g_shouldStop.store(true, std::memory_order_release);
        g_isConnected.store(false, std::memory_order_release);
        g_decodeQueueCv.notify_all();
        SetState(Rfb::RFBSTATE_UNINITIALISED);

        g_client.Close();

        if (g_workerThread.joinable()) {
            g_workerThread.join();
        }
        g_decodeQueueCv.notify_all();
        if (g_decodeThread.joinable()) {
            g_decodeThread.join();
        }
        ClearDecodeQueue();
        {
            std::lock_guard<std::mutex> lock(g_videoLogMutex);
            if (g_videoLog.is_open()) g_videoLog.close();
        }
    }

    void SetDisconnectCallback(DisconnectCallback cb) {
        std::lock_guard<std::mutex> lock(g_disconnectCbMutex);
        g_disconnectCallback = std::move(cb);
    }

    bool IsConnected() {
        return g_isConnected.load(std::memory_order_relaxed);
    }

    Rfb::RfbState GetState() {
        return g_state.load(std::memory_order_relaxed);
    }

    void SendPointer(uint8_t buttonMask, uint16_t x, uint16_t y) {
        if (!g_isConnected) return;

        Rfb::RfbPointerEvent pe;
        pe.messageType = Rfb::CLIENT_POINTER_EVENT;
        pe.buttonMask = buttonMask;
        pe.x = htons(x);
        pe.y = htons(y);

        g_client.SendRaw((const char*)&pe, sizeof(pe));
    }

    void SendKey(WPARAM vk, bool isDown, bool isShiftDown) {
        if (!g_isConnected) return;

        uint32_t keysym = WinVkToKeySym(vk, isShiftDown);
        if (keysym == 0) return;

        Rfb::RfbKeyEvent ke;
        ke.messageType = Rfb::CLIENT_KEY_EVENT;
        ke.downFlag = isDown ? 1 : 0;
        ke.padding = 0;
        ke.key = htonl(keysym);

        g_client.SendRaw((const char*)&ke, sizeof(ke));
    }

    void RequestUpdate(bool incremental) {
        if (!g_isConnected) return;
        if (!incremental) LogVideoEvent("full_update_requested", "initial/non-incremental framebuffer request");

        Rfb::RfbFramebufferUpdateReq req;
        req.messageType = Rfb::CLIENT_FRAMEBUFFER_UPDATE_REQUEST;
        req.incremental = incremental ? 1 : 0;
        req.x = htons(0);
        req.y = htons(0);
        req.width = htons((uint16_t)g_serverWidth);
        req.height = htons((uint16_t)g_serverHeight);

        g_client.SendRaw((const char*)&req, sizeof(req));
    }

    void SetMediaEncryption(const uint8_t rfbKey[32], const uint8_t mediaToken[32]) {
        std::lock_guard<std::mutex> lock(g_mediaKeyMutex);
        if (rfbKey && mediaToken) {
            std::memcpy(g_rfbKey, rfbKey, Crypto::KEY_SIZE);
            std::memcpy(g_mediaToken, mediaToken, Crypto::KEY_SIZE);
            g_hasMediaKey = true;
        } else {
            Crypto::SecureZero(g_rfbKey, sizeof(g_rfbKey));
            Crypto::SecureZero(g_mediaToken, sizeof(g_mediaToken));
            g_hasMediaKey = false;
        }
    }

    void ClearMediaEncryption() {
        std::lock_guard<std::mutex> lock(g_mediaKeyMutex);
        Crypto::SecureZero(g_rfbKey, sizeof(g_rfbKey));
        Crypto::SecureZero(g_mediaToken, sizeof(g_mediaToken));
        g_hasMediaKey = false;
    }

    void SetCompatibilityMode(bool enableRawOnly) {
        g_compatibilityMode.store(enableRawOnly, std::memory_order_release);
    }

    bool IsCompatibilityMode() {
        return g_compatibilityMode.load(std::memory_order_acquire);
    }

    int GetServerWidth() { return g_serverWidth; }
    int GetServerHeight() { return g_serverHeight; }
    std::string GetServerDesktopName() { return g_serverDesktopName; }

} // namespace RfbClient
