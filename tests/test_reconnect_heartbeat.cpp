#include "../Shared/Network.h"
#include "../Shared/Protocol.h"
#include "../Shared/Crypto.h"
#include "../Shared/ControlEnvelope.h"
#include "../Shared/ClipboardManager.h"
#include "../Shared/RFB/RfbDefines.h"
#include "../Shared/RFB/RfbMessages.h"
#include "../Manager/Core/DataReceiver.h"
#include "../Manager/Core/RfbClientSession.h"
#include "../Manager/UI/RemoteWindow.h"
#include "../Manager/UI/FileExplorerWindow.h"
#include "../Manager/UI/TaskManagerWindow.h"
#include "../Manager/UI/ChatWindow.h"
#include "../Manager/Media/AudioPlayer.h"
#include "../Manager/FileTransfer/FileManager.h"

#include <winsock2.h>
#include <windows.h>
#include <iostream>
#include <thread>
#include <chrono>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <vector>

// Minimal link stubs for headless test binary (DataReceiver + RfbClientSession dependencies)
namespace RemoteWindow {
    HWND Create(HINSTANCE, TcpClient*, int, int) { return NULL; }
    HWND GetHwnd() { return NULL; }
    void UpdateFrame(const Protocol::VideoDeltaHeader&, const char*, int) {}
    void UpdateRawFrame(int, int, int, int, const uint32_t*, bool) {}
    void PresentFrame() {}
    bool IsFullscreen() { return false; }
    void ToggleFullscreen() {}
    void SetReconnectCallbacks(std::function<void()>, std::function<void()>) {}
    void NotifyConnectionLost() {}
    void NotifyReconnectProgress(int, int) {}
    void NotifyReconnectSuccess(int, int) {}
    void NotifyReconnectFailed(const std::string&) {}
    bool IsReconnecting() { return false; }
    void Cleanup() {}
}

namespace FileExplorerWindow {
    void Show(HWND, TcpClient*) {}
    void OnDriveListResponse(const std::string&) {}
    void OnDirResponse(const std::string&) {}
    void OnFileInfo(const Protocol::FileInfoPayload&) {}
    void OnFileHeader(const Protocol::FileHeaderPayload&) {}
    void OnFileBatchStart(const Protocol::FileBatchStartPayload&) {}
    void OnFileBatchEnd() {}
    void OnFileChunk(const char*, int) {}
    void OnFileEnd() {}
    void OnFileEndPayload(const Protocol::FileEndPayload&) {}
    void OnFileCancel() {}
    void OnFileError(const std::string&) {}
    bool IsTransferActive() { return false; }
    void CancelCurrentTransfer() {}
    void OnConnectionLost() {}
}

namespace TaskManagerWindow {
    void Show(HWND, TcpClient*) {}
    void UpdateSysInfo(const Protocol::SysInfoPayload&) {}
    void UpdateProcessList(const Protocol::ProcessInfoPayload*, int) {}
}

namespace ChatWindow {
    void Show(HWND, TcpClient*) {}
    void Hide() {}
    void Toggle(HWND, TcpClient*) {}
    bool IsOpen() { return false; }
    int GetUnreadCount() { return 0; }
    void ResetUnreadCount() {}
    void OnMessageReceived(const Protocol::ChatMessagePayload&) {}
    void Cleanup() {}
}

namespace AudioPlayer {
    void Initialize(bool) {}
    void PlayChunk(const char*, int) {}
    void ToggleMute() {}
    bool IsMuted() { return false; }
    void SetVolume(float) {}
    float GetVolume() { return 1.0f; }
    void IncreaseVolume() {}
    void DecreaseVolume() {}
    void Cleanup() {}
}

#define TEST_ASSERT(cond, msg) \
    do { \
        if (!(cond)) { \
            std::cerr << "[FAIL] Line " << __LINE__ << ": " << msg << std::endl; \
            return 1; \
        } \
    } while (0)

static bool SendRfbServerMockHandshake(TcpServer& srv) {
    if (!srv.SendRaw(Rfb::VERSION_3_8_STRING, Rfb::VERSION_STRING_LENGTH)) return false;

    char cliVer[12] = {};
    if (!srv.ReceiveExact(cliVer, 12)) return false;

    uint8_t secTypes[2] = { 1, static_cast<uint8_t>(Rfb::SECURITY_NONE) };
    if (!srv.SendRaw(reinterpret_cast<const char*>(secTypes), 2)) return false;

    uint8_t chosenSec = 0;
    if (!srv.ReceiveExact(reinterpret_cast<char*>(&chosenSec), 1)) return false;

    uint32_t secResult = htonl(Rfb::SECURITY_RESULT_OK);
    if (!srv.SendRaw(reinterpret_cast<const char*>(&secResult), 4)) return false;

    uint8_t sharedFlag = 0;
    if (!srv.ReceiveExact(reinterpret_cast<char*>(&sharedFlag), 1)) return false;

    Rfb::RfbServerInitHeader sInit = {};
    sInit.framebufferWidth = htons(800);
    sInit.framebufferHeight = htons(600);
    sInit.pixelFormat.bitsPerPixel = 32;
    sInit.pixelFormat.depth = 24;
    sInit.pixelFormat.bigEndianFlag = 0;
    sInit.pixelFormat.trueColorFlag = 1;
    sInit.pixelFormat.redMax = htons(255);
    sInit.pixelFormat.greenMax = htons(255);
    sInit.pixelFormat.blueMax = htons(255);
    sInit.pixelFormat.redShift = 16;
    sInit.pixelFormat.greenShift = 8;
    sInit.pixelFormat.blueShift = 0;
    const std::string name = "MockRFB";
    sInit.nameLength = htonl(static_cast<uint32_t>(name.size()));

    std::vector<char> initPkt(sizeof(sInit) + name.size());
    std::memcpy(initPkt.data(), &sInit, sizeof(sInit));
    std::memcpy(initPkt.data() + sizeof(sInit), name.data(), name.size());
    return srv.SendRaw(initPkt.data(), static_cast<int>(initPkt.size()));
}

int TestHeartbeatPingPongEncrypted() {
    std::cout << "[Test 1] TestHeartbeatPingPongEncrypted..." << std::endl;
    constexpr int PORT = 19180;

    uint8_t key[Crypto::KEY_SIZE];
    Crypto::GenerateRandomBytes(key, sizeof(key));

    TcpServer server;
    TEST_ASSERT(server.Start(PORT), "Failed to start mock control server");

    std::atomic<int> pingCount(0);
    std::atomic<bool> stopServer(false);
    std::thread srvThread([&]() {
        if (!server.AcceptConnection(3000)) return;
        server.SetSessionKey(key);

        Protocol::PacketHeader hdr = {};
        std::vector<char> buf;
        std::vector<uint8_t> plain;
        while (!stopServer.load() && server.ReceiveExact(reinterpret_cast<char*>(&hdr), sizeof(hdr))) {
            if (hdr.size > ControlEnvelope::MAX_CONTROL_PAYLOAD) break;
            buf.resize(hdr.size);
            if (hdr.size > 0 && !server.ReceiveExact(buf.data(), static_cast<int>(hdr.size))) break;
            if (hdr.type == Protocol::MSG_ENCRYPTED_CONTROL) {
                Protocol::PacketHeader innerHdr = {};
                if (!ControlEnvelope::UnwrapPacket(key, reinterpret_cast<const uint8_t*>(buf.data()), hdr.size, innerHdr, plain)) {
                    break;
                }
                if (innerHdr.type == Protocol::MSG_PING) {
                    pingCount.fetch_add(1);
                    server.SendPacket(Protocol::MSG_PONG, nullptr, 0);
                }
            }
        }
        server.CloseClient();
    });

    TcpClient client;
    TEST_ASSERT(client.Connect("127.0.0.1", PORT), "Client failed to connect");
    client.SetSessionKey(key);

    std::atomic<int> disconnectCount(0);
    DataReceiver::SetDisconnectCallback([&](const std::string&) {
        disconnectCount.fetch_add(1);
    });
    DataReceiver::Start(&client, nullptr);

    // Wait 3.0s so Manager's 2s heartbeat sends at least 1 encrypted PING and gets PONG back
    std::this_thread::sleep_for(std::chrono::milliseconds(3000));

    TEST_ASSERT(disconnectCount.load() == 0, "Heartbeat PING/PONG should keep connection alive");
    TEST_ASSERT(pingCount.load() >= 1, "Expected at least 1 encrypted MSG_PING from DataReceiver");

    DataReceiver::SetDisconnectCallback(nullptr);
    stopServer.store(true);
    client.Close();
    DataReceiver::Stop();
    server.Close();
    if (srvThread.joinable()) srvThread.join();
    Crypto::SecureZero(key, sizeof(key));

    std::cout << "  -> PASS (pings=" << pingCount.load() << ")\n";
    return 0;
}

int TestClientIdleReceiveTimeout() {
    std::cout << "[Test 2] TestClientIdleReceiveTimeout..." << std::endl;
    constexpr int PORT = 19181;

    TcpServer server;
    TEST_ASSERT(server.Start(PORT), "Failed to start server");

    std::atomic<bool> recvTimedOut(false);
    std::thread srvThread([&]() {
        if (!server.AcceptConnection(3000)) return;
        SOCKET s = server.GetClientSocket();
        DWORD timeoutMs = 1000;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));

        Protocol::PacketHeader hdr = {};
        if (!server.ReceiveExact(reinterpret_cast<char*>(&hdr), sizeof(hdr))) {
            recvTimedOut.store(true);
        }
        server.CloseClient();
    });

    TcpClient client;
    TEST_ASSERT(client.Connect("127.0.0.1", PORT), "Client failed to connect");

    auto t0 = std::chrono::steady_clock::now();
    while (!recvTimedOut.load()) {
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        if (elapsed > 4000) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    TEST_ASSERT(recvTimedOut.load(), "SO_RCVTIMEO should unblock ReceiveExact when peer is silent");

    client.Close();
    server.Close();
    if (srvThread.joinable()) srvThread.join();
    std::cout << "  -> PASS\n";
    return 0;
}

int TestDataReceiverDisconnectCallbackOnce() {
    std::cout << "[Test 3] TestDataReceiverDisconnectCallbackOnce..." << std::endl;
    constexpr int PORT = 19182;

    // Part A: Unexpected drop triggers callback exactly once
    {
        TcpServer server;
        TEST_ASSERT(server.Start(PORT), "Failed to start server");

        std::thread srvThread([&]() {
            if (!server.AcceptConnection(3000)) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            server.CloseClient();
        });

        TcpClient client;
        TEST_ASSERT(client.Connect("127.0.0.1", PORT), "Client failed to connect");

        std::atomic<int> cbCount(0);
        DataReceiver::SetDisconnectCallback([&](const std::string&) {
            cbCount.fetch_add(1);
        });
        DataReceiver::Start(&client, nullptr);

        auto t0 = std::chrono::steady_clock::now();
        while (cbCount.load() == 0) {
            if (std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - t0).count() > 3000) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }

        TEST_ASSERT(cbCount.load() == 1, "Expected DisconnectCallback exactly once on unexpected drop");
        DataReceiver::SetDisconnectCallback(nullptr);
        client.Close();
        DataReceiver::Stop();
        server.Close();
        if (srvThread.joinable()) srvThread.join();
    }

    // Part B: Intentional Stop() triggers callback 0 times
    {
        TcpServer server;
        TEST_ASSERT(server.Start(PORT + 1), "Failed to start server B");

        std::atomic<bool> stopSrv(false);
        std::thread srvThread([&]() {
            if (!server.AcceptConnection(3000)) return;
            while (!stopSrv.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            server.CloseClient();
        });

        TcpClient client;
        TEST_ASSERT(client.Connect("127.0.0.1", PORT + 1), "Client failed to connect B");

        std::atomic<int> cbCount(0);
        DataReceiver::SetDisconnectCallback([&](const std::string&) {
            cbCount.fetch_add(1);
        });
        DataReceiver::Start(&client, nullptr);
        std::this_thread::sleep_for(std::chrono::milliseconds(150));

        DataReceiver::Stop();
        client.Close();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        TEST_ASSERT(cbCount.load() == 0, "Intentional Stop() must not invoke DisconnectCallback");

        DataReceiver::SetDisconnectCallback(nullptr);
        stopSrv.store(true);
        server.Close();
        if (srvThread.joinable()) srvThread.join();
    }

    std::cout << "  -> PASS\n";
    return 0;
}

int TestRfbClientDisconnectJoinsAfterUnexpectedDrop() {
    std::cout << "[Test 4] TestRfbClientDisconnectJoinsAfterUnexpectedDrop..." << std::endl;
    constexpr int PORT = 19184;

    TcpServer server;
    TEST_ASSERT(server.Start(PORT), "Failed to start mock RFB server");

    std::thread srvThread([&]() {
        // Session 1: handshake then abrupt drop
        if (!server.AcceptConnection(3000)) return;
        if (!SendRfbServerMockHandshake(server)) {
            server.CloseClient();
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        server.CloseClient();

        // Session 2: accept reconnect cleanly
        if (!server.AcceptConnection(3000)) return;
        if (!SendRfbServerMockHandshake(server)) {
            server.CloseClient();
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        server.CloseClient();
    });

    std::atomic<int> rfbDiscCount(0);
    RfbClient::SetDisconnectCallback([&](const std::string&) {
        rfbDiscCount.fetch_add(1);
    });

    std::string err;
    TEST_ASSERT(RfbClient::Connect("127.0.0.1", PORT, err), "First RfbClient::Connect failed");
    RfbClient::Start();

    auto t0 = std::chrono::steady_clock::now();
    while (rfbDiscCount.load() == 0) {
        if (std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count() > 3000) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }

    TEST_ASSERT(rfbDiscCount.load() >= 1, "Expected RFB disconnect callback when server dropped");
    // Must join worker/decode threads cleanly even though g_isConnected is already false!
    RfbClient::Disconnect();
    TEST_ASSERT(!RfbClient::IsConnected(), "Expected IsConnected == false after Disconnect");

    // Reconnect a second time to verify no leaked threads or std::terminate
    err.clear();
    TEST_ASSERT(RfbClient::Connect("127.0.0.1", PORT, err), "Second RfbClient::Connect failed");
    RfbClient::SetDisconnectCallback(nullptr);
    RfbClient::Start();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    RfbClient::Disconnect();

    server.Close();
    if (srvThread.joinable()) srvThread.join();
    std::cout << "  -> PASS\n";
    return 0;
}

int TestFileManagerCleanupOnDisconnect() {
    std::cout << "[Test 5] TestFileManagerCleanupOnDisconnect..." << std::endl;
    namespace fs = std::filesystem;

    const std::string baseFile = "tests/tmp_reconnect_abort_test.bin";
    const std::string partFile = baseFile + ".part";
    std::error_code ec;
    fs::remove(baseFile, ec);
    fs::remove(partFile, ec);

    {
        FileManager fm;
        TEST_ASSERT(fm.OpenForWrite(baseFile, 1024, 0x12345678), "OpenForWrite failed");
        const char sample[] = "partial-transfer-data";
        TEST_ASSERT(fm.WriteChunk(sample, sizeof(sample) - 1), "WriteChunk failed");
        TEST_ASSERT(fm.IsOpen(), "FileManager should be open");
        TEST_ASSERT(fs::exists(partFile), ".part temporary file should exist mid-transfer");

        fm.AbortAndCleanup();
        TEST_ASSERT(!fm.IsOpen(), "FileManager should be closed after AbortAndCleanup");
    }

    TEST_ASSERT(!fs::exists(partFile), ".part temporary file must be deleted on disconnect abort");
    TEST_ASSERT(!fs::exists(baseFile), "Incomplete final file must not exist");

    std::cout << "  -> PASS\n";
    return 0;
}

int main() {
    std::cout << "============================================================\n";
    std::cout << "  LANREMOTE - HEARTBEAT, DISCONNECT & RECONNECT SUITE\n";
    std::cout << "============================================================\n";

    Network::Initialize();

    if (TestHeartbeatPingPongEncrypted() != 0) return 1;
    if (TestClientIdleReceiveTimeout() != 0) return 1;
    if (TestDataReceiverDisconnectCallbackOnce() != 0) return 1;
    if (TestRfbClientDisconnectJoinsAfterUnexpectedDrop() != 0) return 1;
    if (TestFileManagerCleanupOnDisconnect() != 0) return 1;

    Network::Cleanup();
    std::cout << "\nALL 5 HEARTBEAT & RECONNECT TESTS PASSED (100%)\n";
    return 0;
}
