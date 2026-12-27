#include "DataReceiver.h"
#include "../../Shared/Protocol.h"
#include "../../Shared/Crypto.h"
#include "../../Shared/ControlEnvelope.h"
#include "../../Shared/ClipboardManager.h"
#include "../UI/RemoteWindow.h"
#include "../UI/TaskManagerWindow.h"
#include "../UI/FileExplorerWindow.h"
#include "../UI/ChatWindow.h"
#include "../Media/AudioPlayer.h"
#include <thread>
#include <vector>
#include <atomic>
#include <cstring>
#include <mutex>
#include <chrono>

namespace {
    std::atomic<bool> g_isRunning(false);
    TcpClient* g_controlClientPtr = nullptr;
    TcpClient* g_audioClientPtr = nullptr;
    std::thread g_controlThread;
    std::thread g_audioThread;
    std::thread g_heartbeatThread;
    std::atomic<uint64_t> g_lastControlRxMs(0);
    std::atomic<bool> g_disconnectNotified(false);
    std::mutex g_cbMutex;
    DataReceiver::DisconnectCallback g_onDisconnect;
    DataReceiver::DisconnectCallback g_onRemoteDisconnect;

    constexpr uint64_t HEARTBEAT_INTERVAL_MS = 2000;
    constexpr uint64_t HEARTBEAT_TIMEOUT_MS  = 7000;

    void NotifyDisconnectOnce(const std::string& reason) {
        if (!g_isRunning.load(std::memory_order_acquire)) return;
        bool expected = false;
        if (!g_disconnectNotified.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            return;
        }
        DataReceiver::DisconnectCallback cb;
        {
            std::lock_guard<std::mutex> lock(g_cbMutex);
            cb = g_onDisconnect;
        }
        if (cb) {
            cb(reason);
        }
    }

    void NotifyRemoteDisconnectOnce(const std::string& reason) {
        if (!g_isRunning.load(std::memory_order_acquire)) return;
        bool expected = false;
        if (!g_disconnectNotified.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            return;
        }
        DataReceiver::DisconnectCallback cb;
        {
            std::lock_guard<std::mutex> lock(g_cbMutex);
            cb = g_onRemoteDisconnect ? g_onRemoteDisconnect : g_onDisconnect;
        }
        if (cb) {
            cb(reason);
        }
    }

    void DispatchControlMessage(Protocol::MessageType type, const char* data, uint32_t size) {
        switch (type) {
            case Protocol::MSG_PONG:
                break;

            case Protocol::MSG_FILE_END: {
                if (data && size >= sizeof(Protocol::FileEndPayload)) {
                    Protocol::FileEndPayload endP;
                    memcpy(&endP, data, sizeof(endP));
                    FileExplorerWindow::OnFileEndPayload(endP);
                } else {
                    FileExplorerWindow::OnFileEnd();
                }
                break;
            }

            case Protocol::MSG_FILE_BATCH_START: {
                if (data && size >= sizeof(Protocol::FileBatchStartPayload)) {
                    Protocol::FileBatchStartPayload batch;
                    memcpy(&batch, data, sizeof(batch));
                    batch.rootName[sizeof(batch.rootName) - 1] = '\0';
                    FileExplorerWindow::OnFileBatchStart(batch);
                }
                break;
            }

            case Protocol::MSG_FILE_BATCH_END: {
                FileExplorerWindow::OnFileBatchEnd();
                break;
            }

            case Protocol::MSG_FILE_CANCEL: {
                FileExplorerWindow::OnFileCancel();
                break;
            }

            case Protocol::MSG_FILE_ERROR: {
                std::string errStr = (data && size > 0) ? std::string(data, size) : "Lỗi truyền tải tệp tin!";
                FileExplorerWindow::OnFileError(errStr);
                break;
            }

            case Protocol::MSG_SYS_INFO_RESPONSE: {
                if (data && size >= sizeof(Protocol::SysInfoPayload)) {
                    Protocol::SysInfoPayload sys;
                    memcpy(&sys, data, sizeof(sys));
                    TaskManagerWindow::UpdateSysInfo(sys);
                }
                break;
            }

            case Protocol::MSG_PROCESS_LIST_RESPONSE: {
                if (data && size >= sizeof(Protocol::ProcessInfoPayload)) {
                    int count = (int)(size / sizeof(Protocol::ProcessInfoPayload));
                    const Protocol::ProcessInfoPayload* pList = (const Protocol::ProcessInfoPayload*)data;
                    TaskManagerWindow::UpdateProcessList(pList, count);
                }
                break;
            }

            case Protocol::MSG_DRIVE_LIST_RESPONSE: {
                if (data && size > 0) {
                    std::string content(data, size);
                    FileExplorerWindow::OnDriveListResponse(content);
                }
                break;
            }

            case Protocol::MSG_DIR_RESPONSE: {
                if (data && size > 0) {
                    std::string content(data, size);
                    FileExplorerWindow::OnDirResponse(content);
                }
                break;
            }

            case Protocol::MSG_FILE_INFO: {
                if (data && size >= sizeof(Protocol::FileHeaderPayload)) {
                    Protocol::FileHeaderPayload header;
                    memcpy(&header, data, sizeof(header));
                    header.relativePath[sizeof(header.relativePath) - 1] = '\0';
                    FileExplorerWindow::OnFileHeader(header);
                } else if (data && size >= sizeof(Protocol::FileInfoPayload)) {
                    Protocol::FileInfoPayload info;
                    memcpy(&info, data, sizeof(info));
                    info.fileName[sizeof(info.fileName) - 1] = '\0';
                    FileExplorerWindow::OnFileInfo(info);
                }
                break;
            }

            case Protocol::MSG_FILE_CHUNK: {
                if (data && size > 0) {
                    FileExplorerWindow::OnFileChunk(data, (int)size);
                }
                break;
            }

            case Protocol::MSG_CHAT_MESSAGE: {
                if (data && size >= sizeof(Protocol::ChatMessagePayload)) {
                    Protocol::ChatMessagePayload chat;
                    memcpy(&chat, data, sizeof(chat));
                    chat.sender[sizeof(chat.sender) - 1] = '\0';
                    chat.message[sizeof(chat.message) - 1] = '\0';
                    ChatWindow::OnMessageReceived(chat);
                }
                break;
            }

            case Protocol::MSG_CLIPBOARD_TEXT: {
                if (data && size > 0 && size <= ClipboardManager::MAX_CLIPBOARD_TEXT_BYTES) {
                    std::string text(data, size);
                    ClipboardManager::WriteText(RemoteWindow::GetHwnd(), text);
                }
                break;
            }

            default:
                break;
        }
    }

    void ReceiveControlLoop(TcpClient* client) {
        Protocol::PacketHeader hdr;
        std::vector<char> rawBuf;
        rawBuf.reserve(64 * 1024);
        std::vector<uint8_t> plainPayload;
        plainPayload.reserve(64 * 1024);

        while (g_isRunning && client->ReceiveExact((char*)&hdr, sizeof(hdr))) {
            // Kiểm tra tính hợp lệ của loại gói tin và kích thước (N-1)
            if (hdr.size > ControlEnvelope::MAX_CONTROL_PAYLOAD || !Protocol::ValidatePacketSize(hdr.type, hdr.size)) break;

            if (hdr.size > 0) {
                rawBuf.resize(hdr.size);
                if (!client->ReceiveExact(rawBuf.data(), (int)hdr.size)) break;
            } else {
                rawBuf.clear();
            }

            if (hdr.type == Protocol::MSG_ENCRYPTED_CONTROL) {
                Protocol::PacketHeader innerHdr;
                bool unwrapOk = client->UnwrapReceivedEncrypted(
                    (const uint8_t*)rawBuf.data(), hdr.size, innerHdr, plainPayload);
                if (!unwrapOk) {
                    break;
                }

                // Kiểm tra gói tin bên trong sau khi giải mã (N-1) và cấm lồng gói mã hóa
                if (innerHdr.type == Protocol::MSG_ENCRYPTED_CONTROL ||
                    !Protocol::ValidatePacketSize(innerHdr.type, innerHdr.size)) {
                    break;
                }

                const char* innerData = (innerHdr.size > 0) ? (const char*)plainPayload.data() : nullptr;
                g_lastControlRxMs.store(GetTickCount64(), std::memory_order_release);
                if (innerHdr.type == Protocol::MSG_DISCONNECT) {
                    NotifyRemoteDisconnectOnce("Người dùng tại máy Client đã chủ động ngắt phiên điều khiển.");
                    break;
                }
                DispatchControlMessage(innerHdr.type, innerData, innerHdr.size);
            } else {
                // C-3: Chặn hạ cấp gói tin rõ khi phiên đã kích hoạt mã hóa
                if (client->HasSessionKey()) {
                    break;
                }
                const char* rawData = (hdr.size > 0) ? rawBuf.data() : nullptr;
                g_lastControlRxMs.store(GetTickCount64(), std::memory_order_release);
                if (hdr.type == Protocol::MSG_DISCONNECT) {
                    NotifyRemoteDisconnectOnce("Người dùng tại máy Client đã chủ động ngắt phiên điều khiển.");
                    break;
                }
                DispatchControlMessage(hdr.type, rawData, hdr.size);
            }
        }
        if (g_isRunning.load(std::memory_order_acquire)) {
            NotifyDisconnectOnce("Kênh điều khiển (Port 8080) bị ngắt kết nối.");
        }
    }

    void HeartbeatLoop(TcpClient* client) {
        if (!client) return;
        uint64_t lastPingSentMs = GetTickCount64();

        while (g_isRunning.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            if (!g_isRunning.load(std::memory_order_acquire)) break;

            uint64_t now = GetTickCount64();
            uint64_t lastRx = g_lastControlRxMs.load(std::memory_order_acquire);
            if (now >= lastRx && (now - lastRx) >= HEARTBEAT_TIMEOUT_MS) {
                client->Close();
                NotifyDisconnectOnce("Hết thời gian chờ phản hồi Heartbeat từ máy Client.");
                break;
            }

            if (now >= lastPingSentMs && (now - lastPingSentMs) >= HEARTBEAT_INTERVAL_MS) {
                lastPingSentMs = now;
                if (!client->SendPacket(Protocol::MSG_PING, nullptr, 0)) {
                    NotifyDisconnectOnce("Gửi gói kiểm tra kết nối (Heartbeat) thất bại.");
                    break;
                }
            }
        }
    }

    void ReceiveAudioLoop(TcpClient* client) {
        if (!client) return;
        Protocol::PacketHeader hdr;
        std::vector<char> buf;
        std::vector<uint8_t> plainPayload;
        buf.reserve(8192);
        plainPayload.reserve(8192);

        while (g_isRunning && client->ReceiveExact((char*)&hdr, sizeof(hdr))) {
            if (hdr.size == 0) continue;
            if (!Protocol::ValidatePacketSize(hdr.type, hdr.size)) break;

            buf.resize(hdr.size);
            if (!client->ReceiveExact(buf.data(), (int)hdr.size)) break;

            if (hdr.type == Protocol::MSG_ENCRYPTED_CONTROL) {
                Protocol::PacketHeader innerHdr;
                if (!client->UnwrapReceivedEncrypted(reinterpret_cast<const uint8_t*>(buf.data()),
                                                     hdr.size, innerHdr, plainPayload)) {
                    break;
                }
                if (innerHdr.type == Protocol::MSG_AUDIO_CHUNK && innerHdr.size > 0 &&
                    Protocol::ValidatePacketSize(innerHdr.type, innerHdr.size)) {
                    AudioPlayer::PlayChunk(reinterpret_cast<const char*>(plainPayload.data()), static_cast<int>(innerHdr.size));
                }
            } else if (hdr.type == Protocol::MSG_AUDIO_CHUNK) {
                // Chống hạ cấp gói âm thanh rõ khi kênh đã kích hoạt mã hóa
                if (client->HasSessionKey()) {
                    break;
                }
                AudioPlayer::PlayChunk(buf.data(), (int)hdr.size);
            }
        }
    }
}

namespace DataReceiver {
    void SetDisconnectCallback(DisconnectCallback cb) {
        std::lock_guard<std::mutex> lock(g_cbMutex);
        g_onDisconnect = std::move(cb);
    }

    void SetRemoteDisconnectCallback(DisconnectCallback cb) {
        std::lock_guard<std::mutex> lock(g_cbMutex);
        g_onRemoteDisconnect = std::move(cb);
    }

    void Start(TcpClient* controlClient, TcpClient* audioClient) {
        if (g_isRunning.load(std::memory_order_acquire)) return;
        if (g_heartbeatThread.joinable()) g_heartbeatThread.join();
        if (g_controlThread.joinable()) g_controlThread.join();
        if (g_audioThread.joinable()) g_audioThread.join();

        g_disconnectNotified.store(false, std::memory_order_release);
        g_lastControlRxMs.store(GetTickCount64(), std::memory_order_release);
        g_controlClientPtr = controlClient;
        g_audioClientPtr = audioClient;
        g_isRunning.store(true, std::memory_order_release);

        if (controlClient) {
            g_controlThread = std::thread(ReceiveControlLoop, controlClient);
            g_heartbeatThread = std::thread(HeartbeatLoop, controlClient);
        }
        if (audioClient) {
            g_audioThread = std::thread(ReceiveAudioLoop, audioClient);
        }
    }

    void Stop() {
        g_isRunning.store(false, std::memory_order_release);
        if (g_controlClientPtr) g_controlClientPtr->Close();
        if (g_audioClientPtr) g_audioClientPtr->Close();

        if (g_heartbeatThread.joinable()) g_heartbeatThread.join();
        if (g_controlThread.joinable()) g_controlThread.join();
        if (g_audioThread.joinable()) g_audioThread.join();

        g_controlClientPtr = nullptr;
        g_audioClientPtr = nullptr;
    }
}
