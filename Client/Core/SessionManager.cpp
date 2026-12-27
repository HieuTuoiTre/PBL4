#include "../../Shared/Network.h"
#include "SessionManager.h"
#include "../../Shared/Protocol.h"
#include "../../Shared/Crypto.h"
#include "../../Shared/ControlEnvelope.h"
#include "../../Shared/ClipboardManager.h"
#include "TrayIcon.h"
#include "../Media/ScreenCapture.h"
#include "../System/InputInjector.h"
#include "../FileTransfer/FileWorker.h"
#include "../Media/AudioCapture.h"
#include "../System/SysMonitor.h"
#include "StatusOverlay.h"
#include "ConnectionAlert.h"
#include "DiscoveryResponder.h"
#include "ClientChatWindow.h"
#include "RfbServerSession.h"
#include "../../Shared/CRC32.h"
#include "../../Shared/PathSanitizer.h"
#include <filesystem>
#include <fstream>
#include <ctime>
#include <thread>
#include <chrono>
#include <vector>
#include <atomic>
#include <cstring>
#include <mutex>

namespace {
    TcpServer g_controlServer;
    TcpServer g_audioServer;

    StatusOverlay g_overlay;
    std::atomic<uint64_t> g_lastInputTimeMs(0);

    std::atomic<bool> g_isRunning(false);
    std::atomic<bool> g_isConnected(false);

    std::atomic<bool> g_fileTransferCancel(false);
    FileWorker g_clientUploadWorker;
    std::string g_uploadTargetDir = "";
    bool g_uploadInBatch = false;
    bool g_uploadFileOpen = false;
    bool g_uploadRejected = false;

    std::string GetDefaultClientUploadDir() {
        wchar_t exePath[MAX_PATH] = {0};
        DWORD len = GetModuleFileNameW(NULL, exePath, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
            std::filesystem::path p(exePath);
            return (p.parent_path() / L"uploads").u8string();
        }
        return "uploads";
    }

    std::string g_expectedSessionToken = "";
    std::mutex g_tokenMutex;

    std::string g_authorizedPeerIP = "";
    uint64_t g_authorizedPeerExpiryTick = 0;
    std::mutex g_authPeerMutex;

    SessionManager::MediaBinding g_activeMediaBinding;
    bool g_rfbSlotConsumed = false;
    std::mutex g_mediaBindingMutex;

    std::atomic<bool> g_requireUserConsent(false);
    std::atomic<bool> g_allowAudio(true);
    std::atomic<bool> g_allowClipboard(true);
    std::atomic<bool> g_allowPlainVncCompat(false);
    std::atomic<bool> g_allowRemoteControl(true);
    std::atomic<uint64_t> g_rejectedInputTotal(0);
    std::atomic<uint64_t> g_lastRejectAuditTick(0);
    std::atomic<uint64_t> g_suppressedRejectCount(0);
    std::mutex g_auditMutex;

    std::string g_currentSessionId = "";
    std::mutex g_sessionIdMutex;

    std::string GetAuditLogPath() {
        wchar_t exePath[MAX_PATH] = {0};
        DWORD len = GetModuleFileNameW(NULL, exePath, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
            std::filesystem::path p(exePath);
            return (p.parent_path() / L"Client_audit.log").u8string();
        }
        return "Client_audit.log";
    }

    bool IpMatchesLocal(const std::string& a, const std::string& b) {
        if (a == b) return true;
        return (a == "127.0.0.1" || a == "localhost") &&
               (b == "127.0.0.1" || b == "localhost");
    }

    void ClearMediaBindingLocked() {
        Crypto::SecureZero(g_activeMediaBinding.rfbKey, sizeof(g_activeMediaBinding.rfbKey));
        Crypto::SecureZero(g_activeMediaBinding.audioKey, sizeof(g_activeMediaBinding.audioKey));
        Crypto::SecureZero(g_activeMediaBinding.mediaToken, sizeof(g_activeMediaBinding.mediaToken));
        g_activeMediaBinding.peerIp.clear();
        g_activeMediaBinding.hasKeys = false;
        g_rfbSlotConsumed = false;
    }

    // Rate-limit chống brute-force mã PIN theo IP (tối đa 5 lần sai -> khóa 30 giây)
    struct AuthRateEntry {
        std::string ip;
        int failCount = 0;
        uint64_t lockoutUntilMs = 0;
    };
    std::vector<AuthRateEntry> g_authRateLimits;
    std::mutex g_rateLimitMutex;

    std::thread g_downloadThread;

    bool IsIpRateLimited(const std::string& ip) {
        if (ip.empty()) return false;
        std::lock_guard<std::mutex> lock(g_rateLimitMutex);
        uint64_t now = GetTickCount64();
        for (const auto& entry : g_authRateLimits) {
            if (entry.ip == ip && entry.lockoutUntilMs > now) {
                return true;
            }
        }
        return false;
    }

    void RecordAuthFailure(const std::string& ip) {
        if (ip.empty()) return;
        std::lock_guard<std::mutex> lock(g_rateLimitMutex);
        uint64_t now = GetTickCount64();
        for (auto& entry : g_authRateLimits) {
            if (entry.ip == ip) {
                if (entry.lockoutUntilMs > 0 && now >= entry.lockoutUntilMs) {
                    entry.failCount = 0;
                    entry.lockoutUntilMs = 0;
                }
                entry.failCount++;
                if (entry.failCount >= 5) {
                    entry.lockoutUntilMs = now + 30000;
                }
                return;
            }
        }
        if (g_authRateLimits.size() >= 64) {
            g_authRateLimits.erase(g_authRateLimits.begin());
        }
        g_authRateLimits.push_back({ip, 1, 0});
    }

    void ResetAuthRateLimit(const std::string& ip) {
        std::lock_guard<std::mutex> lock(g_rateLimitMutex);
        for (auto it = g_authRateLimits.begin(); it != g_authRateLimits.end(); ++it) {
            if (it->ip == ip) {
                g_authRateLimits.erase(it);
                return;
            }
        }
    }

    // Helper: Xác thực handshake Challenge-Response HMAC-SHA256 với select() timeout 3 giây
    bool PerformAuthHandshake(TcpServer& server) {
        SOCKET ctrlSock = server.GetClientSocket();
        if (ctrlSock == INVALID_SOCKET) return false;

        std::string clientIP = server.GetClientIP();
        if (IsIpRateLimited(clientIP)) {
            Protocol::AuthResponsePayload resp = {0};
            resp.status = Protocol::AUTH_REJECTED;
            strncpy_s(resp.message, "Too many failed attempts. Retry later.", sizeof(resp.message) - 1);
            server.SendPacket(Protocol::MSG_AUTH_RESPONSE, (const char*)&resp, sizeof(resp));
            return false;
        }

        // 0. Sinh và gửi serverChallenge (16-byte ngẫu nhiên) trước khi nhận proof từ Manager
        Protocol::AuthChallengePayload challenge = {0};
        Crypto::GenerateRandomBytes(challenge.serverChallenge, sizeof(challenge.serverChallenge));
        if (!server.SendPacket(Protocol::MSG_AUTH_CHALLENGE, (const char*)&challenge, sizeof(challenge))) {
            return false;
        }

        // 1. Thiết lập SO_RCVTIMEO = 3000ms phòng vệ chống treo socket nếu gửi ngắt quãng
        DWORD rcvTimeout = 3000;
        setsockopt(ctrlSock, SOL_SOCKET, SO_RCVTIMEO, (const char*)&rcvTimeout, sizeof(rcvTimeout));

        // 2. Chờ dữ liệu bằng select() trong 3 giây
        fd_set readFds;
        FD_ZERO(&readFds);
        FD_SET(ctrlSock, &readFds);
        timeval tv = { 3, 0 }; // 3s

        int selRet = select(0, &readFds, NULL, NULL, &tv);
        if (selRet <= 0) {
            Protocol::AuthResponsePayload resp = {0};
            resp.status = Protocol::AUTH_TIMEOUT;
            strncpy_s(resp.message, "Authentication timed out (3s)", sizeof(resp.message) - 1);
            server.SendPacket(Protocol::MSG_AUTH_RESPONSE, (const char*)&resp, sizeof(resp));
            return false;
        }

        // 3. Đọc Header
        Protocol::PacketHeader header = { (Protocol::MessageType)0, 0 };
        if (!server.ReceiveExact((char*)&header, sizeof(header))) {
            return false;
        }

        if (header.type != Protocol::MSG_AUTH_REQUEST || header.size != sizeof(Protocol::AuthRequestPayload)) {
            if (header.size > 0 && header.size <= 4096) {
                std::vector<char> dump(header.size);
                server.ReceiveExact(dump.data(), header.size);
            }
            Protocol::AuthResponsePayload resp = {0};
            resp.status = Protocol::AUTH_REJECTED;
            strncpy_s(resp.message, "Expected MSG_AUTH_REQUEST", sizeof(resp.message) - 1);
            server.SendPacket(Protocol::MSG_AUTH_RESPONSE, (const char*)&resp, sizeof(resp));
            return false;
        }

        // 4. Đọc AuthRequestPayload
        Protocol::AuthRequestPayload req = {0};
        if (!server.ReceiveExact((char*)&req, sizeof(req))) {
            return false;
        }

        // 4.1. Kiểm tra phiên bản giao thức (N-1)
        if (req.clientVersion != Protocol::PROTOCOL_VERSION) {
            Protocol::AuthResponsePayload resp = {0};
            resp.status = Protocol::AUTH_VERSION_MISMATCH;
            strncpy_s(resp.message, "Protocol version mismatch", sizeof(resp.message) - 1);
            server.SendPacket(Protocol::MSG_AUTH_RESPONSE, (const char*)&resp, sizeof(resp));
            return false;
        }

        // 5. Dẫn xuất khóa V2 bằng PBKDF2-HMAC-SHA256(PIN, clientChallenge || serverChallenge) và xác thực clientProof
        std::string expectedToken = SessionManager::GetExpectedToken();
        if (expectedToken.empty()) {
            Protocol::AuthResponsePayload resp = {0};
            resp.status = Protocol::AUTH_REJECTED;
            strncpy_s(resp.message, "Session PIN not initialized", sizeof(resp.message) - 1);
            server.SendPacket(Protocol::MSG_AUTH_RESPONSE, (const char*)&resp, sizeof(resp));
            return false;
        }

        Crypto::SessionKeyMaterial material;
        Crypto::DeriveSessionMaterial(
            expectedToken,
            req.clientVersion,
            req.clientChallenge,
            challenge.serverChallenge,
            material
        );

        bool proofOk = Crypto::ConstantTimeCompare(
            reinterpret_cast<const uint8_t*>(req.sessionToken),
            material.clientProof,
            Crypto::SHA256_DIGEST_SIZE
        );

        if (!proofOk) {
            material.Clear();
            RecordAuthFailure(clientIP);
            SessionManager::LogAuditEvent("AUTH_FAILED", "ip=" + clientIP + " reason=invalid_proof");
            Protocol::AuthResponsePayload resp = {0};
            resp.status = Protocol::AUTH_INVALID_TOKEN;
            strncpy_s(resp.message, "Invalid session token", sizeof(resp.message) - 1);
            server.SendPacket(Protocol::MSG_AUTH_RESPONSE, (const char*)&resp, sizeof(resp));
            return false;
        }
        ResetAuthRateLimit(clientIP);

        // 5.1. Nếu người dùng bật chế độ yêu cầu xác nhận trước khi kết nối
        if (SessionManager::IsRequireUserConsent()) {
            std::wstring ipW(clientIP.begin(), clientIP.end());
            std::wstring prompt = L"Máy quản trị (" + ipW + L") muốn kết nối và điều khiển máy tính này.\n\nBạn có cho phép không?";
            int choice = MessageBoxW(NULL, prompt.c_str(), L"LanRemote - Xác nhận phiên điều khiển",
                                     MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2 | MB_TOPMOST | MB_SETFOREGROUND);
            if (choice != IDYES) {
                material.Clear();
                SessionManager::LogAuditEvent("AUTH_DECLINED", "ip=" + clientIP + " reason=user_declined");
                Protocol::AuthResponsePayload resp = {0};
                resp.status = Protocol::AUTH_REJECTED;
                strncpy_s(resp.message, "Connection declined by user", sizeof(resp.message) - 1);
                server.SendPacket(Protocol::MSG_AUTH_RESPONSE, (const char*)&resp, sizeof(resp));
                return false;
            }
        }

        // 6. Xác thực 2 chiều: Phản hồi SUCCESS kèm serverChallenge và serverProof để Manager xác thực Client
        Protocol::AuthResponsePayload resp = {0};
        resp.status = Protocol::AUTH_SUCCESS;
        strncpy_s(resp.message, "Authenticated successfully", sizeof(resp.message) - 1);
        std::memcpy(resp.serverChallenge, challenge.serverChallenge, sizeof(resp.serverChallenge));
        std::memcpy(resp.serverProof, material.serverProof, sizeof(resp.serverProof));

        if (!server.SendPacket(Protocol::MSG_AUTH_RESPONSE, (const char*)&resp, sizeof(resp))) {
            material.Clear();
            return false;
        }

        // 6.1. Sinh correlation session ID cho phiên (N-2)
        uint8_t randId[4];
        Crypto::GenerateRandomBytes(randId, sizeof(randId));
        char sessIdBuf[16];
        snprintf(sessIdBuf, sizeof(sessIdBuf), "SESS-%02X%02X%02X%02X", randId[0], randId[1], randId[2], randId[3]);
        {
            std::lock_guard<std::mutex> lock(g_sessionIdMutex);
            g_currentSessionId = sessIdBuf;
        }

        // Lưu khóa riêng cho kênh RFB 5900 và Audio 8082 + cấp quyền một lần (hạn chờ 30s)
        {
            std::lock_guard<std::mutex> lock(g_mediaBindingMutex);
            ClearMediaBindingLocked();
            g_activeMediaBinding.peerIp = clientIP;
            std::memcpy(g_activeMediaBinding.rfbKey, material.rfbKey, Crypto::KEY_SIZE);
            std::memcpy(g_activeMediaBinding.audioKey, material.audioKey, Crypto::KEY_SIZE);
            std::memcpy(g_activeMediaBinding.mediaToken, material.mediaToken, Crypto::KEY_SIZE);
            g_activeMediaBinding.hasKeys = true;
            g_rfbSlotConsumed = false;
        }
        SessionManager::AuthorizePeer(clientIP, 30000);

        // 7. Kích hoạt khóa đối xứng ChaCha20-Poly1305 tách biệt cho Control (8080) và Audio (8082)
        server.SetSessionKey(material.controlKey, ControlEnvelope::DIR_CTRL_C2M, ControlEnvelope::DIR_CTRL_M2C);
        g_audioServer.SetSessionKey(material.audioKey, ControlEnvelope::DIR_AUDIO_C2M, ControlEnvelope::DIR_AUDIO_M2C);
        material.Clear();

        SessionManager::LogAuditEvent("SESSION_START",
            std::string("id=") + sessIdBuf + " ip=" + clientIP +
            " privilege=" + (SysMonitor::IsRunningAsAdmin() ? "Admin" : "StandardUser"));

        // 8. Thiết lập timeout nhận Control (8s) để phát hiện mất mạng ngầm khi không còn Heartbeat PING từ Manager
        DWORD idleTimeoutMs = 8000;
        setsockopt(ctrlSock, SOL_SOCKET, SO_RCVTIMEO, (const char*)&idleTimeoutMs, sizeof(idleTimeoutMs));
        return true;
    }

    // ==========================================
    // ĐIỀU PHỐI TIN NHẮN DỊCH VỤ QUẢN TRỊ (PORT 8080)
    // ==========================================
    void DispatchClientControlMessage(Protocol::MessageType type, const char* payload, uint32_t size) {
        switch (type) {
            case Protocol::MSG_FILE_DOWNLOAD_REQ: {
                if (payload && size > 0) {
                    std::string reqPath(payload, size);
                    SessionManager::LogAuditEvent("FILE_DOWNLOAD_REQ", "path=" + reqPath);
                    g_fileTransferCancel = true;
                    if (g_downloadThread.joinable()) {
                        g_downloadThread.join();
                    }
                    g_downloadThread = std::thread([reqPath]() {
                        g_fileTransferCancel = false;

                        bool exists = false;
                        bool isDir = false;
                        std::string rootName = "";
                        try {
                            std::filesystem::path rp = std::filesystem::u8path(reqPath);
                            std::error_code ec;
                            exists = std::filesystem::exists(rp, ec);
                            isDir = exists && std::filesystem::is_directory(rp, ec);
                            rootName = rp.filename().u8string();
                            if (rootName.empty()) {
                                rootName = rp.parent_path().filename().u8string();
                            }
                        } catch (...) {}

                        if (!exists) {
                            std::string err = "ERROR: Duong dan khong hop le hoac khong ton tai!";
                            g_controlServer.SendPacket(Protocol::MSG_FILE_ERROR, err.c_str(), (int)err.size());
                            return;
                        }

                        auto items = FileWorker::ScanDirectoryTree(reqPath);
                        if (!isDir && items.empty()) {
                            std::string err = "ERROR: Khong the doc tep tin hoac tep khong ton tai!";
                            g_controlServer.SendPacket(Protocol::MSG_FILE_ERROR, err.c_str(), (int)err.size());
                            return;
                        }

                        bool isBatch = isDir || items.size() > 1;
                        if (isBatch) {
                            uint64_t totalBytes = 0;
                            uint32_t totalFiles = 0;
                            for (const auto& it : items) {
                                if (!it.isDirectory) {
                                    totalBytes += it.fileSize;
                                    totalFiles++;
                                }
                            }
                            Protocol::FileBatchStartPayload batch = {0};
                            batch.totalFiles = totalFiles;
                            batch.totalBytes = totalBytes;
                            strncpy_s(batch.rootName, rootName.c_str(), sizeof(batch.rootName) - 1);
                            g_controlServer.SendPacket(Protocol::MSG_FILE_BATCH_START, (char*)&batch, sizeof(batch));

                            if (isDir && !rootName.empty()) {
                                Protocol::FileHeaderPayload rootHdr = {0};
                                rootHdr.isDirectory = 1;
                                strncpy_s(rootHdr.relativePath, rootName.c_str(), sizeof(rootHdr.relativePath) - 1);
                                g_controlServer.SendPacket(Protocol::MSG_FILE_INFO, (char*)&rootHdr, sizeof(rootHdr));
                            }
                        }

                        bool hadError = false;
                        uint32_t fileIdx = 0;
                        for (const auto& it : items) {
                            if (g_fileTransferCancel || !g_isConnected) break;

                            std::string relPath = it.relativePath;
                            if (isDir && !rootName.empty()) {
                                relPath = relPath.empty() ? rootName : (rootName + "/" + relPath);
                            }

                            if (it.isDirectory) {
                                Protocol::FileHeaderPayload header = {0};
                                header.isDirectory = 1;
                                strncpy_s(header.relativePath, relPath.c_str(), sizeof(header.relativePath) - 1);
                                if (!g_controlServer.SendPacket(Protocol::MSG_FILE_INFO, (char*)&header, sizeof(header))) {
                                    hadError = true;
                                    break;
                                }
                                continue;
                            }

                            FileWorker worker;
                            if (!worker.OpenFileForRead(it.fullPath)) {
                                std::string err = "ERROR: Khong the mo tep de doc (co the dang bi khoa hoac thieu quyen): " + relPath;
                                g_controlServer.SendPacket(Protocol::MSG_FILE_ERROR, err.c_str(), (int)err.size());
                                hadError = true;
                                break;
                            }

                            Protocol::FileHeaderPayload header = {0};
                            header.fileSize = it.fileSize;
                            header.expectedCrc32 = it.crc32;
                            header.totalChunks = (it.fileSize == 0) ? 0 : (uint32_t)((it.fileSize + Protocol::FILE_CHUNK_SIZE - 1) / Protocol::FILE_CHUNK_SIZE);
                            header.isDirectory = 0;
                            strncpy_s(header.relativePath, relPath.c_str(), sizeof(header.relativePath) - 1);

                            if (!g_controlServer.SendPacket(Protocol::MSG_FILE_INFO, (char*)&header, sizeof(header))) {
                                worker.CloseFile();
                                hadError = true;
                                break;
                            }

                            std::vector<char> buffer(Protocol::FILE_CHUNK_SIZE + sizeof(Protocol::FileChunkHeader));
                            Protocol::FileChunkHeader* chkHdr = (Protocol::FileChunkHeader*)buffer.data();
                            char* chunkData = buffer.data() + sizeof(Protocol::FileChunkHeader);

                            uint32_t chunkIdx = 0;
                            uint32_t runningCrc = 0;
                            bool sendFailed = false;

                            while (!worker.IsEOF() && g_isConnected && !g_fileTransferCancel) {
                                int bytesRead = worker.ReadNextChunk(chunkData, Protocol::FILE_CHUNK_SIZE);
                                if (bytesRead > 0) {
                                    chkHdr->chunkIndex = chunkIdx++;
                                    chkHdr->dataLength = static_cast<uint32_t>(bytesRead);
                                    runningCrc = CRC32::Update(runningCrc, chunkData, bytesRead);

                                    int pktLen = (int)(sizeof(Protocol::FileChunkHeader) + bytesRead);
                                    if (!g_controlServer.SendPacket(Protocol::MSG_FILE_CHUNK, buffer.data(), pktLen)) {
                                        sendFailed = true;
                                        break;
                                    }
                                }
                            }
                            worker.CloseFile();

                            if (sendFailed) {
                                hadError = true;
                                break;
                            }

                            if (g_fileTransferCancel) {
                                Protocol::FileEndPayload endP = { fileIdx, runningCrc, Protocol::FILE_STATUS_CANCEL };
                                g_controlServer.SendPacket(Protocol::MSG_FILE_END, (char*)&endP, sizeof(endP));
                                break;
                            }

                            Protocol::FileEndPayload endP = { fileIdx, runningCrc, Protocol::FILE_STATUS_SUCCESS };
                            g_controlServer.SendPacket(Protocol::MSG_FILE_END, (char*)&endP, sizeof(endP));
                            fileIdx++;
                        }

                        if (isBatch && !hadError && !g_fileTransferCancel && g_isConnected) {
                            g_controlServer.SendPacket(Protocol::MSG_FILE_BATCH_END, nullptr, 0);
                        }
                    });
                }
                break;
            }

            case Protocol::MSG_PING: {
                g_controlServer.SendPacket(Protocol::MSG_PONG, nullptr, 0);
                break;
            }

            case Protocol::MSG_DISCONNECT: {
                g_isConnected = false;
                break;
            }

            case Protocol::MSG_SYS_INFO_REQUEST: {
                Protocol::SysInfoPayload sysInfo = SysMonitor::GetSystemInfo();
                g_controlServer.SendPacket(Protocol::MSG_SYS_INFO_RESPONSE, (char*)&sysInfo, sizeof(Protocol::SysInfoPayload));
                break;
            }

            case Protocol::MSG_DRIVE_LIST_REQUEST: {
                std::vector<std::string> drives = FileWorker::GetDrives();
                std::string payloadOut = "";
                for (const auto& d : drives) payloadOut += d + "\n";
                g_controlServer.SendPacket(Protocol::MSG_DRIVE_LIST_RESPONSE, payloadOut.c_str(), (int)payloadOut.size());
                break;
            }

            case Protocol::MSG_DIR_REQUEST: {
                if (payload && size > 0) {
                    std::string path(payload, size);
                    std::string dirContent = FileWorker::GetDirectoryContent(path);
                    g_controlServer.SendPacket(Protocol::MSG_DIR_RESPONSE, dirContent.c_str(), (int)dirContent.size());
                }
                break;
            }

            case Protocol::MSG_PROCESS_LIST_REQUEST: {
                std::vector<Protocol::ProcessInfoPayload> pList = SysMonitor::GetProcessList();
                uint32_t totalBytes = (uint32_t)(pList.size() * sizeof(Protocol::ProcessInfoPayload));
                g_controlServer.SendPacket(Protocol::MSG_PROCESS_LIST_RESPONSE, (char*)pList.data(), totalBytes);
                break;
            }

            case Protocol::MSG_KILL_PROCESS: {
                if (payload && size >= sizeof(uint32_t)) {
                    uint32_t pidToKill = 0;
                    memcpy(&pidToKill, payload, sizeof(uint32_t));
                    std::string reason;
                    if (SysMonitor::IsProtectedProcess(pidToKill, &reason)) {
                        SessionManager::LogAuditEvent("KILL_PROCESS_BLOCKED", "pid=" + std::to_string(pidToKill) + " reason=" + reason);
                    } else {
                        bool killed = SysMonitor::KillProcess(pidToKill);
                        SessionManager::LogAuditEvent("KILL_PROCESS", "pid=" + std::to_string(pidToKill) + " ok=" + (killed ? "1" : "0"));
                    }
                }
                break;
            }

            case Protocol::MSG_CHAT_MESSAGE: {
                if (payload && size >= sizeof(Protocol::ChatMessagePayload)) {
                    Protocol::ChatMessagePayload chat;
                    memcpy(&chat, payload, sizeof(chat));
                    chat.sender[sizeof(chat.sender) - 1] = '\0';
                    chat.message[sizeof(chat.message) - 1] = '\0';
                    ClientChatWindow::OnMessageReceived(chat);
                }
                break;
            }

            case Protocol::MSG_CLIPBOARD_TEXT: {
                if (!SessionManager::IsAllowClipboard()) break;
                if (payload && size > 0 && size <= ClipboardManager::MAX_CLIPBOARD_TEXT_BYTES) {
                    std::string text(payload, size);
                    ClipboardManager::WriteText(TrayIcon::GetHwnd(), text);
                }
                break;
            }

            case Protocol::MSG_SPECIAL_ACTION: {
                if (!SessionManager::IsAllowRemoteControl()) {
                    SessionManager::RecordRejectedInput("special_action");
                    break;
                }
                if (payload && size >= sizeof(Protocol::SpecialActionPayload)) {
                    Protocol::SpecialActionPayload act;
                    memcpy(&act, payload, sizeof(act));
                    InputInjector::InjectSpecialAction(act.actionType);
                }
                break;
            }

            case Protocol::MSG_FILE_CANCEL: {
                g_fileTransferCancel = true;
                g_clientUploadWorker.AbortWrite();
                g_uploadFileOpen = false;
                g_uploadInBatch = false;
                g_uploadRejected = false;
                g_uploadTargetDir.clear();
                break;
            }

            case Protocol::MSG_FILE_UPLOAD_REQ: {
                g_uploadTargetDir.clear();
                g_uploadRejected = false;
                g_fileTransferCancel = false;
                if (payload && size > 0) {
                    std::string targetDir(payload, size);
                    try {
                        std::filesystem::path tp = std::filesystem::u8path(targetDir);
                        std::error_code ec;
                        if (std::filesystem::exists(tp, ec) && std::filesystem::is_directory(tp, ec)) {
                            std::filesystem::path canon = std::filesystem::weakly_canonical(tp, ec);
                            g_uploadTargetDir = (ec ? tp : canon).u8string();
                        } else {
                            g_uploadRejected = true;
                            std::string err = "ERROR: Thu muc dich khong ton tai tren may khach: " + targetDir;
                            g_controlServer.SendPacket(Protocol::MSG_FILE_ERROR, err.c_str(), (int)err.size());
                        }
                    } catch (...) {
                        g_uploadRejected = true;
                        std::string err = "ERROR: Thu muc dich khong hop le: " + targetDir;
                        g_controlServer.SendPacket(Protocol::MSG_FILE_ERROR, err.c_str(), (int)err.size());
                    }
                }
                break;
            }

            case Protocol::MSG_FILE_BATCH_START: {
                if (payload && size >= sizeof(Protocol::FileBatchStartPayload)) {
                    g_uploadInBatch = true;
                    g_fileTransferCancel = false;
                    if (!g_uploadRejected && g_uploadTargetDir.empty()) {
                        g_uploadTargetDir = GetDefaultClientUploadDir();
                    }
                }
                break;
            }

            case Protocol::MSG_FILE_BATCH_END: {
                g_uploadInBatch = false;
                g_uploadFileOpen = false;
                g_uploadRejected = false;
                g_uploadTargetDir.clear();
                break;
            }

            case Protocol::MSG_FILE_INFO: {
                g_uploadFileOpen = false;
                if (g_uploadRejected) break;
                if (payload && size >= sizeof(Protocol::FileHeaderPayload)) {
                    Protocol::FileHeaderPayload hdr;
                    memcpy(&hdr, payload, sizeof(hdr));
                    hdr.relativePath[sizeof(hdr.relativePath) - 1] = '\0';

                    std::string safeBaseDir = g_uploadTargetDir.empty() ? GetDefaultClientUploadDir() : g_uploadTargetDir;
                    std::string safePath;
                    if (!PathSanitizer::ResolveSafePath(safeBaseDir, hdr.relativePath, safePath)) {
                        std::string err = "ERROR: Phat hien Path Traversal hoac duong dan khong hop le: " + std::string(hdr.relativePath);
                        g_controlServer.SendPacket(Protocol::MSG_FILE_ERROR, err.c_str(), (int)err.size());
                        break;
                    }

                    if (hdr.isDirectory) {
                        try {
                            std::error_code ec;
                            std::filesystem::create_directories(std::filesystem::u8path(safePath), ec);
                            if (ec) {
                                std::string err = "ERROR: Khong the tao thu muc (co the thieu quyen ghi): " + safePath;
                                g_controlServer.SendPacket(Protocol::MSG_FILE_ERROR, err.c_str(), (int)err.size());
                            }
                        } catch (...) {
                            std::string err = "ERROR: Khong the tao thu muc: " + safePath;
                            g_controlServer.SendPacket(Protocol::MSG_FILE_ERROR, err.c_str(), (int)err.size());
                        }
                    } else {
                        g_uploadFileOpen = g_clientUploadWorker.OpenFileForWrite(safePath, hdr.fileSize, hdr.expectedCrc32);
                        if (!g_uploadFileOpen) {
                            std::string err = "ERROR: Khong the tao/ghi tep (co the thieu quyen hoac tep dang mo): " + safePath;
                            g_controlServer.SendPacket(Protocol::MSG_FILE_ERROR, err.c_str(), (int)err.size());
                        }
                    }
                } else if (payload && size >= sizeof(Protocol::FileInfoPayload)) {
                    Protocol::FileInfoPayload info;
                    memcpy(&info, payload, sizeof(info));
                    info.fileName[sizeof(info.fileName) - 1] = '\0';
                    std::string safeBaseDir = g_uploadTargetDir.empty() ? GetDefaultClientUploadDir() : g_uploadTargetDir;
                    std::string safeFileName = PathSanitizer::SanitizeFileName(info.fileName);
                    std::string safePath;
                    if (PathSanitizer::ResolveSafePath(safeBaseDir, safeFileName, safePath)) {
                        g_uploadFileOpen = g_clientUploadWorker.OpenFileForWrite(safePath, info.fileSize, 0);
                        if (!g_uploadFileOpen) {
                            std::string err = "ERROR: Khong the tao/ghi tep (co the thieu quyen hoac tep dang mo): " + safePath;
                            g_controlServer.SendPacket(Protocol::MSG_FILE_ERROR, err.c_str(), (int)err.size());
                        }
                    } else {
                        std::string err = "ERROR: Ten file khong hop le!";
                        g_controlServer.SendPacket(Protocol::MSG_FILE_ERROR, err.c_str(), (int)err.size());
                    }
                }
                break;
            }

            case Protocol::MSG_FILE_CHUNK: {
                if (g_uploadFileOpen && !g_uploadRejected && payload && size > 0) {
                    if (size > sizeof(Protocol::FileChunkHeader)) {
                        const Protocol::FileChunkHeader* chk = (const Protocol::FileChunkHeader*)payload;
                        if (chk->dataLength + sizeof(Protocol::FileChunkHeader) == size) {
                            g_clientUploadWorker.WriteChunk(payload + sizeof(Protocol::FileChunkHeader), chk->dataLength);
                            break;
                        }
                    }
                    g_clientUploadWorker.WriteChunk(payload, (int)size);
                }
                break;
            }

            case Protocol::MSG_FILE_END: {
                bool isCancel = false;
                if (payload && size >= sizeof(Protocol::FileEndPayload)) {
                    const Protocol::FileEndPayload* endP = (const Protocol::FileEndPayload*)payload;
                    isCancel = (endP->status == Protocol::FILE_STATUS_CANCEL);
                }
                if (isCancel) {
                    g_clientUploadWorker.AbortWrite();
                    g_uploadFileOpen = false;
                    if (!g_uploadInBatch) {
                        g_uploadTargetDir.clear();
                        g_uploadRejected = false;
                    }
                    break;
                }
                if (!g_uploadFileOpen) {
                    if (!g_uploadInBatch) {
                        g_uploadTargetDir.clear();
                        g_uploadRejected = false;
                    }
                    break;
                }
                bool crcMatch = false;
                bool ok = g_clientUploadWorker.FinalizeWrite(&crcMatch);
                g_uploadFileOpen = false;
                if (!g_uploadInBatch) {
                    g_uploadTargetDir.clear();
                    g_uploadRejected = false;
                }
                if (!crcMatch) {
                    std::string err = "ERROR: CRC32 mismatch on received file!";
                    g_controlServer.SendPacket(Protocol::MSG_FILE_ERROR, err.c_str(), (int)err.size());
                } else if (!ok) {
                    std::string err = "ERROR: Khong the luu hoan tat tep dich (co the tep dang mo hoac thieu quyen)!";
                    g_controlServer.SendPacket(Protocol::MSG_FILE_ERROR, err.c_str(), (int)err.size());
                }
                break;
            }

            default:
                break;
        }
    }

    // ==========================================
    // LUỒNG NHẬN CONTROL (RX): CHỜ LỆNH QUA CỔNG CONTROL (8080) VÀ GIẢI MÃ NẾU CẦN
    // ==========================================
    void ReceiveControlLoop() {
        std::vector<char> rawBuf;
        rawBuf.reserve(64 * 1024);
        std::vector<uint8_t> plainPayload;
        plainPayload.reserve(64 * 1024);

        while (g_isConnected && g_isRunning) {
            Protocol::PacketHeader header;
            if (!g_controlServer.ReceiveExact((char*)&header, sizeof(Protocol::PacketHeader))) {
                g_isConnected = false;
                break;
            }

            // Kiểm tra header size và tính hợp lệ của message type (N-1)
            if (header.size > ControlEnvelope::MAX_CONTROL_PAYLOAD || !Protocol::ValidatePacketSize(header.type, header.size)) {
                g_isConnected = false;
                break;
            }

            if (header.size > 0) {
                rawBuf.resize(header.size);
                if (!g_controlServer.ReceiveExact(rawBuf.data(), (int)header.size)) {
                    g_isConnected = false;
                    break;
                }
            } else {
                rawBuf.clear();
            }

            if (header.type == Protocol::MSG_ENCRYPTED_CONTROL) {
                Protocol::PacketHeader innerHdr;
                bool unwrapOk = g_controlServer.UnwrapReceivedEncrypted(
                    (const uint8_t*)rawBuf.data(), header.size, innerHdr, plainPayload);
                if (!unwrapOk) {
                    SessionManager::LogAuditEvent("CTRL_DECRYPT_OR_REPLAY_REJECTED", "closing session");
                    g_isConnected = false;
                    break;
                }

                // Kiểm tra tính hợp lệ của gói tin bên trong sau khi giải mã (N-1) và cấm lồng gói mã hóa
                if (innerHdr.type == Protocol::MSG_ENCRYPTED_CONTROL ||
                    !Protocol::ValidatePacketSize(innerHdr.type, innerHdr.size)) {
                    g_isConnected = false;
                    break;
                }

                const char* innerData = (innerHdr.size > 0) ? (const char*)plainPayload.data() : nullptr;
                DispatchClientControlMessage(innerHdr.type, innerData, innerHdr.size);
            } else {
                // C-3: Chặn hạ cấp gói tin rõ khi phiên đã kích hoạt mã hóa
                if (g_controlServer.HasSessionKey()) {
                    g_isConnected = false;
                    break;
                }
                DispatchClientControlMessage(header.type, rawBuf.data(), header.size);
            }
        }
        g_isConnected = false;
    }
}

namespace SessionManager {

    void StartServer(int basePort) {
        g_isRunning = true;
        
        // Khởi tạo trạng thái Overlay (chạy ngầm trên luồng UI riêng)
        g_overlay.Initialize();
        g_overlay.SetVisible(false);
        g_overlay.SetState(OverlayState::Disconnected);

        int portControl = basePort;
        int portAudio   = basePort + 2;

        if (!g_controlServer.Start(portControl) ||
            !g_audioServer.Start(portAudio)) {
            g_controlServer.Close();
            g_audioServer.Close();
            return;
        }

        while (g_isRunning) {
            // Bước 1: Chờ Manager kết nối tới cổng Control (kiểm tra g_isRunning mỗi 1 giây)
            if (!g_controlServer.AcceptConnection(1000)) {
                continue;
            }

            // Bước 1.5: Xác thực phiên trên Port 8080 với 3s timeout.
            if (!PerformAuthHandshake(g_controlServer)) {
                g_controlServer.CloseClient();
                continue;
            }

            // Bước 2: Chấp nhận kết nối Audio (8082) tùy chọn trong 1.5 giây, xác minh IP và thẻ bind mã hóa
            if (g_audioServer.AcceptConnection(1500)) {
                std::string audioIP = g_audioServer.GetClientIP();
                bool audioBindOk = false;
                if (SessionManager::IsPeerAuthorized(audioIP)) {
                    SessionManager::MediaBinding mb;
                    if (SessionManager::GetActiveMediaBinding(audioIP, mb)) {
                        g_audioServer.SetSessionKey(mb.audioKey, ControlEnvelope::DIR_AUDIO_C2M, ControlEnvelope::DIR_AUDIO_M2C);
                        SOCKET audioSock = g_audioServer.GetClientSocket();
                        DWORD bindTimeout = 2000;
                        setsockopt(audioSock, SOL_SOCKET, SO_RCVTIMEO, (const char*)&bindTimeout, sizeof(bindTimeout));

                        Protocol::PacketHeader bindHdr = { (Protocol::MessageType)0, 0 };
                        if (g_audioServer.ReceiveExact(reinterpret_cast<char*>(&bindHdr), sizeof(bindHdr)) &&
                            bindHdr.type == Protocol::MSG_ENCRYPTED_CONTROL &&
                            Protocol::ValidatePacketSize(bindHdr.type, bindHdr.size)) {
                            std::vector<uint8_t> cipher(bindHdr.size);
                            if (g_audioServer.ReceiveExact(reinterpret_cast<char*>(cipher.data()), static_cast<int>(bindHdr.size))) {
                                Protocol::PacketHeader innerHdr;
                                std::vector<uint8_t> plainBind;
                                if (g_audioServer.UnwrapReceivedEncrypted(cipher.data(), cipher.size(), innerHdr, plainBind) &&
                                    innerHdr.type == Protocol::MSG_MEDIA_BIND && innerHdr.size == Crypto::KEY_SIZE &&
                                    Crypto::ConstantTimeCompare(plainBind.data(), mb.mediaToken, Crypto::KEY_SIZE)) {
                                    audioBindOk = true;
                                }
                            }
                        }
                        DWORD zeroTimeout = 0;
                        setsockopt(audioSock, SOL_SOCKET, SO_RCVTIMEO, (const char*)&zeroTimeout, sizeof(zeroTimeout));
                        Crypto::SecureZero(mb.rfbKey, sizeof(mb.rfbKey));
                        Crypto::SecureZero(mb.audioKey, sizeof(mb.audioKey));
                        Crypto::SecureZero(mb.mediaToken, sizeof(mb.mediaToken));
                    }
                }
                if (!audioBindOk) {
                    SessionManager::LogAuditEvent("AUDIO_BIND_REJECTED", "ip=" + audioIP);
                    g_audioServer.CloseClient();
                }
            }

            // Phiên kết nối quản trị đã sẵn sàng!
            g_isConnected = true;
            DiscoveryResponder::SetBusy(true);
            InputInjector::ReleaseAllModifiers();
            g_lastInputTimeMs = 0;

            // 1. Hiển thị Pop-up thông báo (tự tắt sau 5s hoặc khi click)
            ConnectionAlert::Show(nullptr, L"Manager is connecting to your device.");

            // 2. Kích hoạt và hiện Overlay trạng thái ở góc phải trên màn hình
            g_overlay.SetVisible(true);
            g_overlay.SetState(SessionManager::IsAllowRemoteControl()
                                   ? OverlayState::ConnectedViewing
                                   : OverlayState::ConnectedViewOnly);

            // 3. Khởi tạo cửa sổ chat cho máy khách
            ClientChatWindow::Initialize(&g_controlServer);

            // Bắt đầu thu âm và gửi mã hóa ChaCha20-Poly1305 qua cổng Audio (8082) nếu Client cho phép
            AudioCapture::Start([](const char* buffer, int size) {
                if (g_isConnected && SessionManager::IsAllowAudio() &&
                    g_audioServer.GetClientSocket() != INVALID_SOCKET) {
                    g_audioServer.SendPacket(Protocol::MSG_AUDIO_CHUNK, buffer, size);
                }
            });

            // Khởi chạy luồng nhận điều khiển dịch vụ quản trị
            std::thread rxThread(ReceiveControlLoop);

            // Giám sát trạng thái kết nối
            while (g_isConnected && g_isRunning) {
                // Tự động chuyển từ "Controlling" về "Monitoring" (hoặc "View-Only" nếu bị khóa) nếu quản lý ngưng thao tác > 1.5 giây
                if (g_lastInputTimeMs > 0 && (GetTickCount64() - g_lastInputTimeMs > 1500)) {
                    g_overlay.SetState(SessionManager::IsAllowRemoteControl()
                                           ? OverlayState::ConnectedViewing
                                           : OverlayState::ConnectedViewOnly);
                    g_lastInputTimeMs = 0;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }

            // Mất kết nối hoặc app dừng: Dọn dẹp phiên hiện tại
            SessionManager::LogAuditEvent("SESSION_END", "id=" + SessionManager::GetCurrentSessionId());
            g_isConnected = false;
            g_fileTransferCancel = true;
            SessionManager::RevokeAuthorizedPeer();
            RfbServer::DisconnectClient();
            ClipboardManager::Reset();
            DiscoveryResponder::SetBusy(false);
            InputInjector::ReleaseAllModifiers();
            AudioCapture::Stop();
            ClientChatWindow::Close();
            g_controlServer.CloseClient();
            g_audioServer.CloseClient();

            // Cập nhật trạng thái và ẩn overlay khi Manager ngắt kết nối
            g_overlay.SetState(OverlayState::Disconnected);
            g_overlay.SetVisible(false);

            if (rxThread.joinable()) rxThread.join();
            if (g_downloadThread.joinable()) g_downloadThread.join();
            g_clientUploadWorker.AbortWrite();
            g_uploadFileOpen = false;
            g_uploadInBatch = false;
            g_uploadRejected = false;
            g_uploadTargetDir.clear();
        }

        SessionManager::RevokeAuthorizedPeer();
        RfbServer::DisconnectClient();
        g_controlServer.Close();
        g_audioServer.Close();
        g_overlay.Destroy();
        ClientChatWindow::Close();
    }

    void Stop() {
        g_isRunning = false;
        g_isConnected = false;
        g_fileTransferCancel = true;
        SessionManager::RevokeAuthorizedPeer();
        RfbServer::DisconnectClient();
        ClipboardManager::Reset();
        DiscoveryResponder::SetBusy(false);
        InputInjector::ReleaseAllModifiers();
        AudioCapture::Stop();
        ClientChatWindow::Close();
        g_controlServer.Close();
        g_audioServer.Close();
        if (g_downloadThread.joinable() && std::this_thread::get_id() != g_downloadThread.get_id()) {
            g_downloadThread.join();
        }
        g_overlay.Destroy();
    }

    void SetExpectedToken(const std::string& token) {
        std::lock_guard<std::mutex> lock(g_tokenMutex);
        g_expectedSessionToken = token;
    }

    std::string GetExpectedToken() {
        std::lock_guard<std::mutex> lock(g_tokenMutex);
        return g_expectedSessionToken;
    }

    void DisconnectCurrentSession(const std::string& reason) {
        SessionManager::LogAuditEvent("SESSION_USER_DISCONNECT", reason);
        g_isConnected = false;
        g_fileTransferCancel = true;
        SessionManager::RevokeAuthorizedPeer();
        bool sentDisconnect = g_controlServer.SendPacket(Protocol::MSG_DISCONNECT, nullptr, 0);
        if (sentDisconnect) {
            // Chờ ngắn để gói MSG_DISCONNECT tới Manager trước khi đóng socket RFB/Control
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        RfbServer::DisconnectClient();
        g_controlServer.CloseClient();
        g_audioServer.CloseClient();
    }

    std::string GenerateNewPin(int length, bool alphanumeric) {
        {
            std::lock_guard<std::mutex> lock(g_rateLimitMutex);
            g_authRateLimits.clear();
        }
        if (length < 6) length = 6;
        if (length > 16) length = 16;

        std::string newPin;
        newPin.reserve(static_cast<size_t>(length));
        if (alphanumeric) {
            static const char kAlphabet[] = "23456789ABCDEFGHJKLMNPQRSTUVWXYZ"; // 32 ký tự dễ đọc
            constexpr size_t kAlphaLen = 32;
            std::vector<uint8_t> rnd(static_cast<size_t>(length));
            Crypto::GenerateRandomBytes(rnd.data(), rnd.size());
            for (int i = 0; i < length; ++i) {
                newPin.push_back(kAlphabet[rnd[static_cast<size_t>(i)] % kAlphaLen]);
            }
            Crypto::SecureZero(rnd.data(), rnd.size());
        } else {
            static const char kDigits[] = "0123456789";
            std::vector<uint8_t> rnd(static_cast<size_t>(length));
            Crypto::GenerateRandomBytes(rnd.data(), rnd.size());
            for (int i = 0; i < length; ++i) {
                newPin.push_back(kDigits[rnd[static_cast<size_t>(i)] % 10]);
            }
            Crypto::SecureZero(rnd.data(), rnd.size());
        }
        SetExpectedToken(newPin);
        return newPin;
    }

    bool IsPeerAuthorized(const std::string& ip) {
        std::lock_guard<std::mutex> lock(g_authPeerMutex);
        if (g_authorizedPeerIP.empty()) return false;
        if (!IpMatchesLocal(ip, g_authorizedPeerIP)) return false;

        if (g_isConnected.load(std::memory_order_acquire)) return true;
        return (GetTickCount64() < g_authorizedPeerExpiryTick);
    }

    void AuthorizePeer(const std::string& ip, uint64_t durationMs) {
        std::lock_guard<std::mutex> lock(g_authPeerMutex);
        g_authorizedPeerIP = ip;
        g_authorizedPeerExpiryTick = GetTickCount64() + durationMs;
    }

    void RevokeAuthorizedPeer() {
        {
            std::lock_guard<std::mutex> lock(g_authPeerMutex);
            g_authorizedPeerIP.clear();
            g_authorizedPeerExpiryTick = 0;
        }
        {
            std::lock_guard<std::mutex> mLock(g_mediaBindingMutex);
            ClearMediaBindingLocked();
        }
        {
            std::lock_guard<std::mutex> sLock(g_sessionIdMutex);
            g_currentSessionId.clear();
        }
    }

    bool GetActiveMediaBinding(const std::string& peerIp, MediaBinding& outBinding) {
        std::lock_guard<std::mutex> lock(g_mediaBindingMutex);
        if (!g_activeMediaBinding.hasKeys) return false;
        if (!IpMatchesLocal(peerIp, g_activeMediaBinding.peerIp)) return false;
        outBinding = g_activeMediaBinding;
        return true;
    }

    bool TryConsumeRfbSlot(const std::string& peerIp) {
        std::lock_guard<std::mutex> lock(g_mediaBindingMutex);
        if (!g_activeMediaBinding.hasKeys) return false;
        if (!IpMatchesLocal(peerIp, g_activeMediaBinding.peerIp)) return false;
        if (g_rfbSlotConsumed) return false; // Chặn kết nối RFB thứ 2 cùng IP / sau NAT
        g_rfbSlotConsumed = true;
        return true;
    }

    void ReleaseRfbSlot() {
        std::lock_guard<std::mutex> lock(g_mediaBindingMutex);
        g_rfbSlotConsumed = false;
    }

    void SetRequireUserConsent(bool enable) { g_requireUserConsent.store(enable, std::memory_order_release); }
    bool IsRequireUserConsent() { return g_requireUserConsent.load(std::memory_order_acquire); }
    void SetAllowAudio(bool enable) { g_allowAudio.store(enable, std::memory_order_release); }
    bool IsAllowAudio() { return g_allowAudio.load(std::memory_order_acquire); }
    void SetAllowClipboard(bool enable) { g_allowClipboard.store(enable, std::memory_order_release); }
    bool IsAllowClipboard() { return g_allowClipboard.load(std::memory_order_acquire); }
    void SetAllowPlainVncCompat(bool enable) {
        g_allowPlainVncCompat.store(enable, std::memory_order_release);
        if (!enable && !g_isConnected.load(std::memory_order_acquire) && RfbServer::IsClientConnected()) {
            LogAuditEvent("SESSION_USER_DISCONNECT", "plain_vnc_compat_disabled");
            RfbServer::DisconnectClient();
        }
    }
    bool IsAllowPlainVncCompat() { return g_allowPlainVncCompat.load(std::memory_order_acquire); }

    void SetAllowRemoteControl(bool enable, const std::string& source) {
        g_allowRemoteControl.store(enable, std::memory_order_release);
        if (!enable) {
            InputInjector::ReleaseAllModifiers();
        }
        LogAuditEvent("CONTROL_PERMISSION_CHANGED",
                      std::string("allow=") + (enable ? "1" : "0") + " source=" + source);
        if (g_isConnected.load(std::memory_order_acquire)) {
            g_overlay.SetState(enable ? OverlayState::ConnectedViewing : OverlayState::ConnectedViewOnly);
        }
    }

    bool IsAllowRemoteControl() {
        return g_allowRemoteControl.load(std::memory_order_acquire);
    }

    void RecordRejectedInput(const std::string& kind) {
        uint64_t total = g_rejectedInputTotal.fetch_add(1, std::memory_order_relaxed) + 1;
        uint64_t now = GetTickCount64();
        uint64_t last = g_lastRejectAuditTick.load(std::memory_order_acquire);
        if (last == 0 || (now - last) >= 1000) {
            if (g_lastRejectAuditTick.compare_exchange_strong(last, now, std::memory_order_acq_rel)) {
                uint64_t suppressed = g_suppressedRejectCount.exchange(0, std::memory_order_acq_rel);
                std::string sessId = GetCurrentSessionId();
                LogAuditEvent("INPUT_REJECTED_VIEW_ONLY",
                              "kind=" + kind +
                              " suppressed=" + std::to_string(suppressed) +
                              " total=" + std::to_string(total) +
                              " session=" + (sessId.empty() ? "none" : sessId));
                return;
            }
        }
        g_suppressedRejectCount.fetch_add(1, std::memory_order_relaxed);
    }

    uint64_t GetRejectedInputCount() {
        return g_rejectedInputTotal.load(std::memory_order_acquire);
    }

    void ResetRejectedInputCount() {
        g_rejectedInputTotal.store(0, std::memory_order_release);
        g_lastRejectAuditTick.store(0, std::memory_order_release);
        g_suppressedRejectCount.store(0, std::memory_order_release);
    }

    void LogAuditEvent(const std::string& eventType, const std::string& detail) {
        std::lock_guard<std::mutex> lock(g_auditMutex);
        std::ofstream ofs(GetAuditLogPath(), std::ios::app | std::ios::out);
        if (!ofs.is_open()) return;
        std::time_t now = std::time(nullptr);
        std::tm tmBuf = {};
        localtime_s(&tmBuf, &now);
        char ts[32] = {0};
        std::strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tmBuf);
        ofs << "[" << ts << "] " << eventType << " " << detail << "\n";
    }

    std::string GetCurrentSessionId() {
        std::lock_guard<std::mutex> lock(g_sessionIdMutex);
        return g_currentSessionId;
    }

    bool IsConnected() {
        return g_isConnected.load(std::memory_order_acquire);
    }

    bool SendClipboardText(const std::string& text) {
        if (!g_isConnected.load(std::memory_order_acquire)) return false;
        if (!IsAllowClipboard()) return false;
        if (text.empty() || text.size() > ClipboardManager::MAX_CLIPBOARD_TEXT_BYTES) return false;
        return g_controlServer.SendPacket(Protocol::MSG_CLIPBOARD_TEXT, text.data(), (int)text.size());
    }
}
