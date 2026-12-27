// Cong cu do ro ri tai nguyen cua Client.exe qua N chu ky ket noi / ngat (Muc B.13).
//
// Cach dung (chay tren CUNG MAY voi Client.exe dang mo):
//   stress_session_cycles.exe <ip> <PIN> <so_chu_ky> <mode> [duong_dan_tep_lon] [delay_ms]
//     mode = clean : xac thuc 8080 + RFB 5900 (AEAD) + Audio 8082, nhan 1 khung hinh, dong binh thuong
//     mode = abort : nhu tren nhung dong DOT NGOT (RST) ca 3 kenh khi dang nhan khung hinh
//     mode = file  : yeu cau tai 1 tep lon qua 8080 roi dong DOT NGOT khi dang truyen
//   Mac dinh delay giua cac chu ky = 1500 ms.
//
// Moi 10 chu ky (sau khi cho on dinh 2 giay) tool lay mau Thread / Handle / Socket / RAM rieng cua Client.exe.

#include "../Shared/Network.h"
#include "../Shared/Protocol.h"
#include "../Shared/Crypto.h"
#include "../Shared/ControlEnvelope.h"
#include "../Shared/RFB/RfbDefines.h"
#include "../Shared/RFB/RfbMessages.h"

#include <windows.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <iphlpapi.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace {

struct Metrics {
    DWORD threads = 0;
    DWORD handles = 0;
    DWORD sockets = 0;
    double privateMB = 0.0;
    bool ok = false;
};

DWORD FindPidByName(const wchar_t* name) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe = {};
    pe.dwSize = sizeof(pe);
    DWORD pid = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, name) == 0) {
                pid = pe.th32ProcessID;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return pid;
}

Metrics Sample(DWORD pid) {
    Metrics m;
    HANDLE h = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
    if (!h) return m;

    GetProcessHandleCount(h, &m.handles);
    PROCESS_MEMORY_COUNTERS_EX pmc = {};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(h, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        m.privateMB = static_cast<double>(pmc.PrivateUsage) / (1024.0 * 1024.0);
    }
    CloseHandle(h);

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 te = {};
        te.dwSize = sizeof(te);
        if (Thread32First(snap, &te)) {
            do {
                if (te.th32OwnerProcessID == pid) ++m.threads;
            } while (Thread32Next(snap, &te));
        }
        CloseHandle(snap);
    }

    ULONG size = 0;
    GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_ALL, 0);
    std::vector<char> buf(size + 4096);
    size = static_cast<ULONG>(buf.size());
    if (GetExtendedTcpTable(buf.data(), &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_ALL, 0) == NO_ERROR) {
        auto* table = reinterpret_cast<PMIB_TCPTABLE_OWNER_PID>(buf.data());
        for (DWORD i = 0; i < table->dwNumEntries; ++i) {
            const auto& row = table->table[i];
            if (row.dwOwningPid == pid && row.dwState != MIB_TCP_STATE_LISTEN) ++m.sockets;
        }
    }

    m.ok = true;
    return m;
}

void SetRecvTimeout(SOCKET s, DWORD ms) {
    if (s != INVALID_SOCKET) setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&ms), sizeof(ms));
}

void AbortClose(TcpClient& c) {
    SOCKET s = c.GetConnectSocket();
    if (s != INVALID_SOCKET) {
        linger l = { 1, 0 }; // RST thay vi FIN
        setsockopt(s, SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&l), sizeof(l));
    }
    c.Close();
}

bool RunCycle(const std::string& ip, const std::string& pin, const std::string& mode,
              const std::string& filePath, std::string& err) {
    TcpClient ctrl, audio, rfb;

    // ---- 1. TCP 8080: xac thuc 2 chieu V2 ----
    if (!ctrl.Connect(ip, Protocol::PORT_CONTROL)) { err = "connect 8080 that bai"; return false; }
    SetRecvTimeout(ctrl.GetConnectSocket(), 5000);

    Protocol::PacketHeader hdr = {};
    if (!ctrl.ReceiveExact(reinterpret_cast<char*>(&hdr), sizeof(hdr)) ||
        hdr.type != Protocol::MSG_AUTH_CHALLENGE || hdr.size != sizeof(Protocol::AuthChallengePayload)) {
        err = "khong nhan duoc MSG_AUTH_CHALLENGE (Client chua san sang?)";
        return false;
    }
    Protocol::AuthChallengePayload challenge = {};
    if (!ctrl.ReceiveExact(reinterpret_cast<char*>(&challenge), sizeof(challenge))) { err = "doc challenge loi"; return false; }

    Protocol::AuthRequestPayload req = {};
    req.clientVersion = Protocol::PROTOCOL_VERSION;
    Crypto::GenerateRandomBytes(req.clientChallenge, sizeof(req.clientChallenge));
    Crypto::SessionKeyMaterial mat;
    Crypto::DeriveSessionMaterial(pin, req.clientVersion, req.clientChallenge, challenge.serverChallenge, mat);
    std::memcpy(req.sessionToken, mat.clientProof, Crypto::SHA256_DIGEST_SIZE);
    if (!ctrl.SendPacket(Protocol::MSG_AUTH_REQUEST, reinterpret_cast<const char*>(&req), sizeof(req))) {
        err = "gui AUTH_REQUEST loi"; mat.Clear(); return false;
    }

    if (!ctrl.ReceiveExact(reinterpret_cast<char*>(&hdr), sizeof(hdr)) ||
        hdr.type != Protocol::MSG_AUTH_RESPONSE || hdr.size != sizeof(Protocol::AuthResponsePayload)) {
        err = "khong nhan duoc AUTH_RESPONSE"; mat.Clear(); return false;
    }
    Protocol::AuthResponsePayload resp = {};
    if (!ctrl.ReceiveExact(reinterpret_cast<char*>(&resp), sizeof(resp))) { err = "doc AUTH_RESPONSE loi"; mat.Clear(); return false; }
    if (resp.status != Protocol::AUTH_SUCCESS) {
        err = "xac thuc that bai (sai PIN? status=" + std::to_string(resp.status) + ")"; mat.Clear(); return false;
    }
    if (!Crypto::ConstantTimeCompare(resp.serverProof, mat.serverProof, Crypto::SHA256_DIGEST_SIZE)) {
        err = "serverProof sai"; mat.Clear(); return false;
    }
    ctrl.SetSessionKey(mat.controlKey, ControlEnvelope::DIR_CTRL_M2C, ControlEnvelope::DIR_CTRL_C2M);

    // ---- 2. TCP 8082: Audio + MSG_MEDIA_BIND ----
    if (audio.Connect(ip, Protocol::PORT_AUDIO)) {
        audio.SetSessionKey(mat.audioKey, ControlEnvelope::DIR_AUDIO_M2C, ControlEnvelope::DIR_AUDIO_C2M);
        audio.SendPacket(Protocol::MSG_MEDIA_BIND, reinterpret_cast<const char*>(mat.mediaToken), Crypto::KEY_SIZE);
    }

    // ---- 3. TCP 5900: RFB 3.8 + SECURITY_LANREMOTE_AEAD ----
    if (!rfb.Connect(ip, Rfb::PORT_VNC)) { err = "connect 5900 that bai"; mat.Clear(); return false; }
    SetRecvTimeout(rfb.GetConnectSocket(), 5000);

    char ver[13] = {};
    if (!rfb.ReceiveExact(ver, 12) || !rfb.SendRaw(Rfb::VERSION_3_8_STRING, 12)) { err = "RFB ProtocolVersion loi"; mat.Clear(); return false; }
    uint8_t numSec = 0;
    if (!rfb.ReceiveExact(reinterpret_cast<char*>(&numSec), 1) || numSec == 0) { err = "RFB SecurityTypes loi"; mat.Clear(); return false; }
    std::vector<uint8_t> secList(numSec);
    if (!rfb.ReceiveExact(reinterpret_cast<char*>(secList.data()), numSec)) { err = "RFB doc SecurityTypes loi"; mat.Clear(); return false; }
    bool hasAead = false;
    for (uint8_t t : secList) if (t == static_cast<uint8_t>(Rfb::SECURITY_LANREMOTE_AEAD)) hasAead = true;
    if (!hasAead) { err = "Client khong cung cap SECURITY_LANREMOTE_AEAD"; mat.Clear(); return false; }

    uint8_t chosen = static_cast<uint8_t>(Rfb::SECURITY_LANREMOTE_AEAD);
    uint8_t bindProof[Crypto::SHA256_DIGEST_SIZE] = {};
    Crypto::ComputeRfbBindProof(mat.rfbKey, mat.mediaToken, bindProof);
    uint32_t secResult = 0xFFFFFFFFu;
    if (!rfb.SendRaw(reinterpret_cast<const char*>(&chosen), 1) ||
        !rfb.SendRaw(reinterpret_cast<const char*>(bindProof), sizeof(bindProof)) ||
        !rfb.ReceiveExact(reinterpret_cast<char*>(&secResult), 4) || ntohl(secResult) != 0) {
        err = "RFB bind proof bi tu choi"; mat.Clear(); return false;
    }
    rfb.EnableEncryptedStream(mat.rfbKey, ControlEnvelope::DIR_RFB_M2C, ControlEnvelope::DIR_RFB_C2M);

    Rfb::RfbClientInit cinit = {};
    cinit.sharedFlag = 1;
    Rfb::RfbServerInitHeader sinit = {};
    if (!rfb.SendRaw(reinterpret_cast<const char*>(&cinit), sizeof(cinit)) ||
        !rfb.ReceiveExact(reinterpret_cast<char*>(&sinit), sizeof(sinit))) {
        err = "RFB ClientInit/ServerInit loi"; mat.Clear(); return false;
    }
    uint32_t nameLen = ntohl(sinit.nameLength);
    if (nameLen > 2048) { err = "ServerInit nameLength bat thuong"; mat.Clear(); return false; }
    std::vector<char> name(nameLen + 1, 0);
    if (nameLen > 0 && !rfb.ReceiveExact(name.data(), static_cast<int>(nameLen))) { err = "doc ten may loi"; mat.Clear(); return false; }

    // SetEncodings (Tight + Raw) roi yeu cau 1 khung hinh day du
    int32_t encs[2] = { static_cast<int32_t>(htonl(static_cast<uint32_t>(Rfb::ENCODING_TIGHT))),
                        static_cast<int32_t>(htonl(static_cast<uint32_t>(Rfb::ENCODING_RAW))) };
    Rfb::RfbSetEncodingsHeader eh = {};
    eh.messageType = Rfb::CLIENT_SET_ENCODINGS;
    eh.padding = 0;
    eh.numEncodings = htons(2);
    std::vector<char> encPkt(sizeof(eh) + sizeof(encs));
    std::memcpy(encPkt.data(), &eh, sizeof(eh));
    std::memcpy(encPkt.data() + sizeof(eh), encs, sizeof(encs));

    Rfb::RfbFramebufferUpdateReq fur = {};
    fur.messageType = Rfb::CLIENT_FRAMEBUFFER_UPDATE_REQUEST;
    fur.incremental = 0;
    fur.x = 0;
    fur.y = 0;
    fur.width = sinit.framebufferWidth;   // da o dang big-endian
    fur.height = sinit.framebufferHeight;

    if (!rfb.SendRaw(encPkt.data(), static_cast<int>(encPkt.size())) ||
        !rfb.SendRaw(reinterpret_cast<const char*>(&fur), sizeof(fur))) {
        err = "gui SetEncodings/UpdateRequest loi"; mat.Clear(); return false;
    }
    uint8_t updHdr[4] = {};
    if (!rfb.ReceiveExact(reinterpret_cast<char*>(updHdr), 4) || updHdr[0] != Rfb::SERVER_FRAMEBUFFER_UPDATE) {
        err = "khong nhan duoc FramebufferUpdate"; mat.Clear(); return false;
    }
    mat.Clear();

    // ---- 4. Kich ban rieng cho tung mode ----
    if (mode == "file" && !filePath.empty()) {
        ctrl.SendPacket(Protocol::MSG_FILE_DOWNLOAD_REQ, filePath.data(), static_cast<int>(filePath.size()));
        std::this_thread::sleep_for(std::chrono::milliseconds(400)); // de luong tai bat dau chay
    } else {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }

    if (mode == "abort" || mode == "file") {
        AbortClose(rfb);
        AbortClose(audio);
        AbortClose(ctrl);
    } else {
        rfb.Close();
        audio.Close();
        ctrl.Close();
    }
    return true;
}

void PrintRow(std::ostream& os, const std::string& label, const Metrics& m) {
    os << std::left << std::setw(10) << label
       << std::right << std::setw(9) << m.threads
       << std::setw(9) << m.handles
       << std::setw(9) << m.sockets
       << std::setw(14) << std::fixed << std::setprecision(1) << m.privateMB << "\n";
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 5) {
        std::cout << "Cach dung: stress_session_cycles.exe <ip> <PIN> <so_chu_ky> <clean|abort|file> [tep_lon] [delay_ms]\n";
        return 2;
    }
    const std::string ip = argv[1];
    const std::string pin = argv[2];
    const int cycles = std::atoi(argv[3]);
    const std::string mode = argv[4];
    const std::string filePath = (argc >= 6) ? argv[5] : "";
    const int delayMs = (argc >= 7) ? std::atoi(argv[6]) : 1500;
    if (cycles <= 0 || (mode != "clean" && mode != "abort" && mode != "file")) {
        std::cout << "Tham so khong hop le.\n";
        return 2;
    }
    if (mode == "file" && filePath.empty()) {
        std::cout << "Mode file can duong dan tep lon tren may Client.\n";
        return 2;
    }

    Network::Initialize();

    const DWORD pid = FindPidByName(L"Client.exe");
    if (pid == 0) {
        std::cout << "Khong tim thay Client.exe dang chay. Hay mo Client.exe tren cung may roi chay lai.\n";
        Network::Cleanup();
        return 3;
    }
    std::cout << "Client.exe PID=" << pid << " | mode=" << mode << " | so chu ky=" << cycles << "\n";

    // Khoi dong nhe 3 chu ky (khong tinh) de Client nap het tai nguyen cache (GDI+, audio...) truoc khi lay moc goc
    std::string err;
    for (int i = 0; i < 3; ++i) {
        if (!RunCycle(ip, pin, "clean", "", err)) {
            std::cout << "Chu ky khoi dong that bai: " << err << "\n";
            Network::Cleanup();
            return 4;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
    }
    std::this_thread::sleep_for(std::chrono::seconds(2));
    const Metrics baseline = Sample(pid);
    if (!baseline.ok) {
        std::cout << "Khong do duoc Client.exe (thieu quyen?).\n";
        Network::Cleanup();
        return 5;
    }

    std::ofstream csv("stress_cycles_" + mode + ".csv");
    csv << "cycle,threads,handles,sockets,private_mb\n";
    csv << "0," << baseline.threads << "," << baseline.handles << "," << baseline.sockets << "," << baseline.privateMB << "\n";

    std::cout << "\n" << std::left << std::setw(10) << "Chu ky" << std::right << std::setw(9) << "Thread"
              << std::setw(9) << "Handle" << std::setw(9) << "Socket" << std::setw(14) << "Private(MB)" << "\n";
    std::cout << std::string(51, '-') << "\n";
    PrintRow(std::cout, "0 (goc)", baseline);

    int failures = 0;
    Metrics last = baseline;
    Metrics peak = baseline;
    for (int i = 1; i <= cycles; ++i) {
        if (!RunCycle(ip, pin, mode, filePath, err)) {
            ++failures;
            std::cout << "  [chu ky " << i << "] loi: " << err << "\n";
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));

        if (i % 10 == 0 || i == cycles) {
            std::this_thread::sleep_for(std::chrono::seconds(2)); // cho Client don dep xong
            Metrics m = Sample(pid);
            if (!m.ok) { std::cout << "Mat Client.exe (co the da crash!) tai chu ky " << i << "\n"; return 6; }
            PrintRow(std::cout, std::to_string(i), m);
            csv << i << "," << m.threads << "," << m.handles << "," << m.sockets << "," << m.privateMB << "\n";
            last = m;
            if (m.threads > peak.threads) peak.threads = m.threads;
            if (m.handles > peak.handles) peak.handles = m.handles;
            if (m.sockets > peak.sockets) peak.sockets = m.sockets;
            if (m.privateMB > peak.privateMB) peak.privateMB = m.privateMB;
        }
    }

    std::cout << std::string(51, '-') << "\n";
    std::cout << "Chu ky that bai : " << failures << "/" << cycles << "\n";
    std::cout << "Chenh lech cuoi so voi moc goc: Thread " << static_cast<long>(last.threads) - static_cast<long>(baseline.threads)
              << ", Handle " << static_cast<long>(last.handles) - static_cast<long>(baseline.handles)
              << ", Socket " << static_cast<long>(last.sockets) - static_cast<long>(baseline.sockets)
              << ", Private " << std::showpos << std::fixed << std::setprecision(1) << (last.privateMB - baseline.privateMB) << std::noshowpos << " MB\n";
    std::cout << "Dinh (peak) trong luc do: Thread " << peak.threads << ", Handle " << peak.handles
              << ", Socket " << peak.sockets << ", Private " << peak.privateMB << " MB\n";
    std::cout << "File CSV: stress_cycles_" << mode << ".csv\n";

    Network::Cleanup();
    return failures == 0 ? 0 : 1;
}
