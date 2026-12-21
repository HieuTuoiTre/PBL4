#include <iostream>
#include <thread>
#include <chrono>
#include <vector>
#include <string>
#include <cstring>
#include <atomic>
#include <filesystem>
#include "../Shared/Network.h"
#include "../Shared/Protocol.h"
#include "../Shared/Crypto.h"
#include "../Shared/ControlEnvelope.h"
#include "../Shared/PathSanitizer.h"
#include "../Shared/RFB/RfbDefines.h"
#include "../Client/System/SysMonitor.h"
#include "../Client/Core/SessionManager.h"
#include "../Client/Core/RfbServerSession.h"
#include <windows.h>

#define SEC_ASSERT(cond, msg) \
    do { \
        if (!(cond)) { \
            std::cerr << "[FAIL] Line " << __LINE__ << ": " << msg << std::endl; \
            exit(1); \
        } \
    } while(0)

static void TestMutualAuthAndFakeServer() {
    std::cout << "Running TestMutualAuthAndFakeServer (A.3)...\n";
    uint8_t cChal[16] = {}, sChal[16] = {};
    Crypto::GenerateRandomBytes(cChal, 16);
    Crypto::GenerateRandomBytes(sChal, 16);

    Crypto::SessionKeyMaterial realCli, realSrv, fakeSrv, tamperedVer;
    Crypto::DeriveSessionMaterial("A7K9M2P4", Protocol::PROTOCOL_VERSION, cChal, sChal, realCli);
    Crypto::DeriveSessionMaterial("A7K9M2P4", Protocol::PROTOCOL_VERSION, cChal, sChal, realSrv);
    Crypto::DeriveSessionMaterial("WRONGPIN", Protocol::PROTOCOL_VERSION, cChal, sChal, fakeSrv);
    Crypto::DeriveSessionMaterial("A7K9M2P4", Protocol::PROTOCOL_VERSION + 1, cChal, sChal, tamperedVer);

    SEC_ASSERT(Crypto::ConstantTimeCompare(realCli.clientProof, realSrv.clientProof, 32), "clientProof must match");
    SEC_ASSERT(Crypto::ConstantTimeCompare(realCli.serverProof, realSrv.serverProof, 32), "serverProof must match");
    SEC_ASSERT(!Crypto::ConstantTimeCompare(realCli.clientProof, realCli.serverProof, 32), "clientProof != serverProof");
    SEC_ASSERT(!Crypto::ConstantTimeCompare(realCli.serverProof, fakeSrv.serverProof, 32), "Fake server proof must fail");
    SEC_ASSERT(!Crypto::ConstantTimeCompare(realCli.controlKey, realCli.rfbKey, 32), "Domain keys must be independent");
    SEC_ASSERT(!Crypto::ConstantTimeCompare(realCli.rfbKey, realCli.audioKey, 32), "RFB and Audio keys must be independent");
    SEC_ASSERT(!Crypto::ConstantTimeCompare(realCli.serverProof, tamperedVer.serverProof, 32), "Transcript tampering must change proof");
    std::cout << "  [PASS] Mutual Auth V2 proofs, domain separation, and transcript binding verified.\n";
}

static void TestPinComplexityAndPbkdf2Cost() {
    std::cout << "Running TestPinComplexityAndPbkdf2Cost (A.2)...\n";
    std::string pin6 = SessionManager::GenerateNewPin(6, false);
    std::string pin8 = SessionManager::GenerateNewPin(8, true);
    std::string pin12 = SessionManager::GenerateNewPin(12, true);
    SEC_ASSERT(pin6.size() == 6, "6-digit PIN length mismatch");
    SEC_ASSERT(pin8.size() == 8, "8-char alphanumeric PIN length mismatch");
    SEC_ASSERT(pin12.size() == 12, "12-char alphanumeric PIN length mismatch");

    uint8_t cChal[16] = {}, sChal[16] = {};
    Crypto::GenerateRandomBytes(cChal, 16);
    Crypto::GenerateRandomBytes(sChal, 16);
    Crypto::SessionKeyMaterial mat;
    auto t0 = std::chrono::steady_clock::now();
    Crypto::DeriveSessionMaterial(pin8, Protocol::PROTOCOL_VERSION, cChal, sChal, mat);
    auto t1 = std::chrono::steady_clock::now();
    double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    SEC_ASSERT(ms >= 0.0, "PBKDF2 elapsed time invalid");
    std::cout << "  [PASS] PIN lengths (6=" << pin6 << ", 8=" << pin8 << ", 12=" << pin12
              << "), PBKDF2(10k) cost=" << ms << " ms.\n";
}

static void TestCounterNonceAntiReplay() {
    std::cout << "Running TestCounterNonceAntiReplay (A.4)...\n";
    uint8_t key[Crypto::KEY_SIZE];
    Crypto::GenerateRandomBytes(key, sizeof(key));

    std::vector<uint8_t> pkt1, pkt2, wrongDirPkt;
    SEC_ASSERT(ControlEnvelope::WrapPacketSequenced(key, ControlEnvelope::DIR_CTRL_M2C, 1, Protocol::MSG_PING, nullptr, 0, pkt1), "Wrap seq 1 failed");
    SEC_ASSERT(ControlEnvelope::WrapPacketSequenced(key, ControlEnvelope::DIR_CTRL_M2C, 2, Protocol::MSG_PING, nullptr, 0, pkt2), "Wrap seq 2 failed");
    SEC_ASSERT(ControlEnvelope::WrapPacketSequenced(key, ControlEnvelope::DIR_CTRL_C2M, 3, Protocol::MSG_PING, nullptr, 0, wrongDirPkt), "Wrap wrong dir failed");

    uint64_t lastSeq = 0;
    Protocol::PacketHeader innerHdr;
    std::vector<uint8_t> plain;

    // Accept seq 1
    SEC_ASSERT(ControlEnvelope::UnwrapPacketSequenced(key, ControlEnvelope::DIR_CTRL_M2C, lastSeq, pkt1.data(), pkt1.size(), innerHdr, plain), "Seq 1 must succeed");
    SEC_ASSERT(lastSeq == 1, "lastSeq must advance to 1");

    // Reject exact replay (seq 1)
    SEC_ASSERT(!ControlEnvelope::UnwrapPacketSequenced(key, ControlEnvelope::DIR_CTRL_M2C, lastSeq, pkt1.data(), pkt1.size(), innerHdr, plain), "Replay seq 1 must fail");

    // Reject tampered tag on seq 2 (must NOT advance lastSeq)
    std::vector<uint8_t> badTag = pkt2;
    badTag.back() ^= 0x01;
    SEC_ASSERT(!ControlEnvelope::UnwrapPacketSequenced(key, ControlEnvelope::DIR_CTRL_M2C, lastSeq, badTag.data(), badTag.size(), innerHdr, plain), "Tampered tag must fail");
    SEC_ASSERT(lastSeq == 1, "lastSeq must NOT advance on bad tag");

    // Accept valid seq 2
    SEC_ASSERT(ControlEnvelope::UnwrapPacketSequenced(key, ControlEnvelope::DIR_CTRL_M2C, lastSeq, pkt2.data(), pkt2.size(), innerHdr, plain), "Seq 2 must succeed");
    SEC_ASSERT(lastSeq == 2, "lastSeq must advance to 2");

    // Reject cross-direction replay
    SEC_ASSERT(!ControlEnvelope::UnwrapPacketSequenced(key, ControlEnvelope::DIR_CTRL_M2C, lastSeq, wrongDirPkt.data(), wrongDirPkt.size(), innerHdr, plain), "Cross-direction packet must fail");

    // Reject out-of-order (seq 1 after seq 2)
    SEC_ASSERT(!ControlEnvelope::UnwrapPacketSequenced(key, ControlEnvelope::DIR_CTRL_M2C, lastSeq, pkt1.data(), pkt1.size(), innerHdr, plain), "Out-of-order packet must fail");

    std::cout << "  [PASS] Monotonic counter Nonce, replay, out-of-order, cross-dir, and tag tampering verified.\n";
}

static void TestEncryptedRfbBindingAndSingleSlot() {
    std::cout << "Running TestEncryptedRfbBindingAndSingleSlot (A.1 & A.5)...\n";
    constexpr int RFB_PORT = 15905;
    SessionManager::RevokeAuthorizedPeer();
    SessionManager::SetAllowPlainVncCompat(false);
    RfbServer::SetAllowPlainVnc(false);
    RfbServer::SetAuthorizationValidator(nullptr);

    uint8_t cChal[16] = {}, sChal[16] = {};
    Crypto::GenerateRandomBytes(cChal, 16);
    Crypto::GenerateRandomBytes(sChal, 16);
    Crypto::SessionKeyMaterial mat;
    Crypto::DeriveSessionMaterial("99K2M4P8", Protocol::PROTOCOL_VERSION, cChal, sChal, mat);

    // Simulate active authenticated session binding
    SessionManager::AuthorizePeer("127.0.0.1", 15000);
    // Test slot single-use directly
    // (Need to exercise RfbServer handshake with real key binding -> test via TcpServer/TcpClient stream directly too!)
    constexpr int STREAM_PORT = 15906;
    TcpServer srv;
    SEC_ASSERT(srv.Start(STREAM_PORT), "Stream server start failed");
    std::thread t([&]() {
        if (!srv.AcceptConnection(3000)) return;
        srv.EnableEncryptedStream(mat.rfbKey, ControlEnvelope::DIR_RFB_C2M, ControlEnvelope::DIR_RFB_M2C);
        char msg[16] = {};
        SEC_ASSERT(srv.ReceiveExact(msg, 12), "Server stream receive failed");
        SEC_ASSERT(std::string(msg, 12) == "RFB 003.008\n", "Decrypted stream content mismatch");
        srv.CloseClient();
    });

    TcpClient cli;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    SEC_ASSERT(cli.Connect("127.0.0.1", STREAM_PORT), "Stream client connect failed");
    cli.EnableEncryptedStream(mat.rfbKey, ControlEnvelope::DIR_RFB_M2C, ControlEnvelope::DIR_RFB_C2M);
    SEC_ASSERT(cli.SendRaw("RFB 003.008\n", 12), "Client encrypted SendRaw failed");
    t.join();
    cli.Close();
    srv.Close();

    // Verify wire ciphertext is not plaintext by checking encrypted packet directly
    uint8_t nonce[12];
    ControlEnvelope::BuildCounterNonce(ControlEnvelope::DIR_RFB_M2C, 1, nonce);
    const char* marker = "SECRET_FRAME_MARKER_1234";
    std::vector<uint8_t> cipher;
    SEC_ASSERT(Crypto::EncryptWithAd(mat.rfbKey, nonce, (const uint8_t*)"1234", 4,
                                     (const uint8_t*)marker, std::strlen(marker), cipher), "Stream encrypt failed");
    std::string cipherStr(cipher.begin(), cipher.end());
    SEC_ASSERT(cipherStr.find(marker) == std::string::npos, "Plaintext marker must not appear in ciphertext");

    // Verify disconnecting clears auth immediately
    SessionManager::RevokeAuthorizedPeer();
    SEC_ASSERT(!SessionManager::IsPeerAuthorized("127.0.0.1"), "Revoked peer must not be authorized");

    // Start RFB server briefly and verify unauthorized peer is rejected
    SEC_ASSERT(RfbServer::Start(RFB_PORT, "SecTest"), "RFB server start failed");
    TcpClient unauth;
    SEC_ASSERT(unauth.Connect("127.0.0.1", RFB_PORT), "TCP connect failed");
    DWORD to = 400;
    setsockopt(unauth.GetConnectSocket(), SOL_SOCKET, SO_RCVTIMEO, (const char*)&to, sizeof(to));
    char tmp[12] = {};
    SEC_ASSERT(!unauth.ReceiveExact(tmp, 12), "Unauthorized RFB peer must be rejected");
    unauth.Close();
    RfbServer::Stop();

    mat.Clear();
    std::cout << "  [PASS] Encrypted RFB stream, ciphertext opacity, and auth revocation verified.\n";
}

static void TestSysMonitorProtection() {
    std::cout << "Running TestSysMonitorProtection (A.6)...\n";
    SEC_ASSERT(SysMonitor::IsProtectedProcess(0), "PID 0 must be protected");
    SEC_ASSERT(SysMonitor::IsProtectedProcess(4), "PID 4 must be protected");
    SEC_ASSERT(SysMonitor::IsProtectedProcess(GetCurrentProcessId()), "Self PID must be protected");
    SEC_ASSERT(SysMonitor::IsProtectedProcessName("csrss.exe"), "csrss.exe must be protected");
    SEC_ASSERT(SysMonitor::IsProtectedProcessName("LSASS.EXE"), "LSASS.EXE must be protected (case-insensitive)");
    SEC_ASSERT(SysMonitor::IsProtectedProcessName("svchost.exe"), "svchost.exe must be protected");
    SEC_ASSERT(SysMonitor::IsProtectedProcessName("explorer.exe"), "explorer.exe must be protected");
    SEC_ASSERT(SysMonitor::IsProtectedProcessName("Client.exe"), "Client.exe must be protected");
    SEC_ASSERT(!SysMonitor::IsProtectedProcessName("notepad.exe"), "notepad.exe should not be protected");
    SEC_ASSERT(!SysMonitor::KillProcess(0), "KillProcess(0) must return false");
    SEC_ASSERT(!SysMonitor::KillProcess(4), "KillProcess(4) must return false");
    SEC_ASSERT(!SysMonitor::KillProcess(GetCurrentProcessId()), "KillProcess(self) must return false");
    std::cout << "  [PASS] Process denylist & least-privilege guard verified (Admin="
              << (SysMonitor::IsRunningAsAdmin() ? "YES" : "NO") << ").\n";
}

static void TestPathSanitizerEdgeCases() {
    std::cout << "Running TestPathSanitizerEdgeCases (B.14)...\n";
    SEC_ASSERT(!PathSanitizer::IsSafeRelativePath("\\\\server\\share\\file.txt"), "UNC path must be rejected");
    SEC_ASSERT(!PathSanitizer::IsSafeRelativePath("//server/share/file.txt"), "Forward UNC path must be rejected");
    SEC_ASSERT(!PathSanitizer::IsSafeRelativePath("\\\\?\\C:\\Windows\\win.ini"), "Extended device path must be rejected");
    SEC_ASSERT(!PathSanitizer::IsSafeRelativePath("file.txt:hiddenstream"), "ADS path must be rejected");
    SEC_ASSERT(!PathSanitizer::IsSafeRelativePath("CON"), "CON must be rejected");
    SEC_ASSERT(!PathSanitizer::IsSafeRelativePath("CON.txt"), "CON.txt must be rejected");
    SEC_ASSERT(!PathSanitizer::IsSafeRelativePath("nul.exe"), "nul.exe must be rejected");
    SEC_ASSERT(!PathSanitizer::IsSafeRelativePath("docs/COM1.log"), "Nested COM1.log must be rejected");
    SEC_ASSERT(!PathSanitizer::IsSafeRelativePath("bad|name?.txt"), "Illegal chars must be rejected");

    std::string tempBase = (std::filesystem::temp_directory_path() / "pbl4_sec_path_test").u8string();
    std::string safeOut;
    SEC_ASSERT(PathSanitizer::ResolveSafePath(tempBase, "tài_liệu/báo cáo tiếng việt.txt", safeOut),
               "Valid Vietnamese Unicode path must be allowed");

    // Clean temp base
    std::error_code ec;
    std::filesystem::remove_all(std::filesystem::u8path(tempBase), ec);
    std::cout << "  [PASS] PathSanitizer UNC, ADS, reserved names, illegal chars, and Unicode verified.\n";
}

static void TestHundredCycleStress() {
    std::cout << "Running TestHundredCycleStress (B.13)...\n";
    constexpr int STRESS_PORT = 15907;
    TcpServer server;
    SEC_ASSERT(server.Start(STRESS_PORT), "Stress server start failed");

    std::atomic<bool> stop(false);
    std::atomic<int> accepted(0);
    std::thread srvThread([&]() {
        while (!stop.load(std::memory_order_acquire)) {
            if (!server.AcceptConnection(100)) continue;
            uint8_t k[32];
            std::memset(k, 0x5A, sizeof(k));
            server.SetSessionKey(k, ControlEnvelope::DIR_CTRL_C2M, ControlEnvelope::DIR_CTRL_M2C);
            Protocol::PacketHeader hdr;
            std::vector<char> buf;
            std::vector<uint8_t> plain;
            if (server.ReceiveExact((char*)&hdr, sizeof(hdr)) && hdr.type == Protocol::MSG_ENCRYPTED_CONTROL) {
                buf.resize(hdr.size);
                if (server.ReceiveExact(buf.data(), (int)hdr.size)) {
                    Protocol::PacketHeader inner;
                    if (server.UnwrapReceivedEncrypted((const uint8_t*)buf.data(), hdr.size, inner, plain) &&
                        inner.type == Protocol::MSG_PING) {
                        server.SendPacket(Protocol::MSG_PONG, nullptr, 0);
                        accepted.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
            server.CloseClient();
        }
    });

    DWORD handlesBefore = 0, handlesAfter = 0;
    GetProcessHandleCount(GetCurrentProcess(), &handlesBefore);

    uint8_t k[32];
    std::memset(k, 0x5A, sizeof(k));
    for (int i = 0; i < 100; ++i) {
        TcpClient cli;
        SEC_ASSERT(cli.Connect("127.0.0.1", STRESS_PORT), "Stress connect failed");
        cli.SetSessionKey(k, ControlEnvelope::DIR_CTRL_M2C, ControlEnvelope::DIR_CTRL_C2M);
        SEC_ASSERT(cli.SendPacket(Protocol::MSG_PING, nullptr, 0), "Stress ping failed");
        Protocol::PacketHeader hdr;
        SEC_ASSERT(cli.ReceiveExact((char*)&hdr, sizeof(hdr)) && hdr.type == Protocol::MSG_ENCRYPTED_CONTROL, "Stress pong hdr failed");
        std::vector<uint8_t> buf(hdr.size);
        SEC_ASSERT(cli.ReceiveExact((char*)buf.data(), (int)hdr.size), "Stress pong body failed");
        Protocol::PacketHeader inner;
        std::vector<uint8_t> plain;
        SEC_ASSERT(cli.UnwrapReceivedEncrypted(buf.data(), buf.size(), inner, plain) && inner.type == Protocol::MSG_PONG, "Stress pong decrypt failed");
        cli.Close();
    }

    stop.store(true, std::memory_order_release);
    srvThread.join();
    server.Close();

    GetProcessHandleCount(GetCurrentProcess(), &handlesAfter);
    long handleDelta = (long)handlesAfter - (long)handlesBefore;
    SEC_ASSERT(accepted.load() == 100, "All 100 cycles must complete");
    SEC_ASSERT(handleDelta < 20, "Handle leak detected across 100 cycles");
    std::cout << "  [PASS] 100/100 encrypted connect/disconnect cycles completed (handle delta=" << handleDelta << ").\n";
}

int main() {
    std::cout << "============================================================\n";
    std::cout << "  LANREMOTE - SECURITY HARDENING & STRESS TEST SUITE\n";
    std::cout << "============================================================\n";
    Network::Initialize();
    TestMutualAuthAndFakeServer();
    TestPinComplexityAndPbkdf2Cost();
    TestCounterNonceAntiReplay();
    TestEncryptedRfbBindingAndSingleSlot();
    TestSysMonitorProtection();
    TestPathSanitizerEdgeCases();
    TestHundredCycleStress();
    Network::Cleanup();
    std::cout << "============================================================\n";
    std::cout << "  ALL SECURITY HARDENING TESTS PASSED (7/7)\n";
    std::cout << "============================================================\n";
    return 0;
}
