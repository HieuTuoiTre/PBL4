#include "../../Shared/Network.h"
#include "../../Shared/Crypto.h"
#include "../../Shared/ControlEnvelope.h"
#include "../../Shared/RFB/RfbDefines.h"

#include "DataReceiver.h"
#include "RfbClientSession.h"

#include "../UI/RemoteWindow.h"
#include "../UI/InputHandler.h"
#include "../Media/AudioPlayer.h"
#include "../UI/ConnectWindow.h"

#include <windows.h>
#include <timeapi.h>

#include <gdiplus.h>

#include <cstring>
#include <string>
#include <atomic>
#include <thread>
#include <chrono>

#pragma comment(lib, "gdiplus.lib")

TcpClient g_controlClient;

TcpClient g_audioClient;

std::string g_managerSessionToken = "";

enum class ConnectResult {
    Success,
    NetworkError,
    AuthFatalError
};

std::atomic<bool> g_sessionEnding(false);
std::atomic<bool> g_reconnectActive(false);
std::thread g_reconnectThread;
std::string g_activeTargetIP = "";

constexpr int MAX_RECONNECT_ATTEMPTS = 10;
constexpr int RECONNECT_DELAY_MS = 3000;

void SetManagerSessionToken(const std::string& token) {
    g_managerSessionToken = token;
}

std::string GetManagerSessionToken() {
    return g_managerSessionToken;
}

ConnectResult ConnectAllDetailed(const std::string& ip, std::string& outError) {

    // Chế độ tương thích VNC thuần (TightVNC / RealVNC Server): kết nối trực tiếp cổng 5900
    if (RfbClient::IsCompatibilityMode()) {
        RfbClient::ClearMediaEncryption();
        std::string rfbError = "";
        if (!RfbClient::Connect(ip, Rfb::PORT_VNC, rfbError)) {
            outError = "Kết nối VNC (Port 5900) thất bại: " + (rfbError.empty() ? "Không phản hồi" : rfbError);
            return ConnectResult::NetworkError;
        }
        return ConnectResult::Success;
    }

    // 1. Thử kết nối kênh Quản trị (Port 8080) và thực hiện xác thực 2 chiều PBKDF2 + HMAC-SHA256
    bool ctrlOk = false;
    bool fatalAuthError = false;
    std::string authError = "";
    Crypto::SessionKeyMaterial sessionMaterial;
    if (g_controlClient.Connect(ip, Protocol::PORT_CONTROL)) {
        SOCKET ctrlSock = g_controlClient.GetConnectSocket();

        auto waitReadable = [](SOCKET s, int sec) -> bool {
            fd_set fds;
            FD_ZERO(&fds);
            FD_SET(s, &fds);
            timeval tv = { sec, 0 };
            return select(0, &fds, NULL, NULL, &tv) > 0;
        };

        auto isFatalAuthStatus = [](uint8_t status) -> bool {
            return status == Protocol::AUTH_INVALID_TOKEN ||
                   status == Protocol::AUTH_REJECTED ||
                   status == Protocol::AUTH_VERSION_MISMATCH;
        };

        auto mapAuthError = [](const Protocol::AuthResponsePayload& authResp) -> std::string {
            if (authResp.status == Protocol::AUTH_INVALID_TOKEN) {
                return "Mã PIN xác thực không chính xác! Vui lòng kiểm tra mã PIN hiển thị trên máy Client.";
            } else if (authResp.status == Protocol::AUTH_TIMEOUT) {
                return "Xác thực phiên bị quá thời gian chờ (Timeout).";
            } else if (authResp.status == Protocol::AUTH_VERSION_MISMATCH) {
                return "Phiên bản giao thức không tương thích giữa Manager và Client (Version Mismatch). Vui lòng cập nhật phần mềm lên cùng phiên bản.";
            } else if (authResp.status == Protocol::AUTH_REJECTED) {
                if (authResp.message[0] != '\0') {
                    return std::string("Kết nối bị từ chối: ") + authResp.message;
                }
                return "Kết nối bị từ chối do định dạng gói tin hoặc giới hạn thử mã PIN.";
            }
            return std::string("Máy Client từ chối kết nối: ") + authResp.message;
        };

        if (waitReadable(ctrlSock, 3)) {
            Protocol::PacketHeader chalHeader = { (Protocol::MessageType)0, 0 };
            if (g_controlClient.ReceiveExact((char*)&chalHeader, sizeof(chalHeader))) {
                if (chalHeader.type == Protocol::MSG_AUTH_RESPONSE &&
                    chalHeader.size == sizeof(Protocol::AuthResponsePayload)) {
                    Protocol::AuthResponsePayload earlyResp = {0};
                    if (g_controlClient.ReceiveExact((char*)&earlyResp, sizeof(earlyResp))) {
                        earlyResp.message[sizeof(earlyResp.message) - 1] = '\0';
                        authError = mapAuthError(earlyResp);
                        fatalAuthError = isFatalAuthStatus(earlyResp.status);
                    }
                } else if (chalHeader.type == Protocol::MSG_AUTH_CHALLENGE &&
                           chalHeader.size == sizeof(Protocol::AuthChallengePayload)) {
                    Protocol::AuthChallengePayload chal = {0};
                    if (g_controlClient.ReceiveExact((char*)&chal, sizeof(chal))) {
                        Protocol::AuthRequestPayload authReq = {0};
                        authReq.clientVersion = Protocol::PROTOCOL_VERSION;
                        Crypto::GenerateRandomBytes(authReq.clientChallenge, sizeof(authReq.clientChallenge));

                        Crypto::DeriveSessionMaterial(
                            g_managerSessionToken,
                            authReq.clientVersion,
                            authReq.clientChallenge,
                            chal.serverChallenge,
                            sessionMaterial
                        );
                        std::memcpy(authReq.sessionToken, sessionMaterial.clientProof, Crypto::SHA256_DIGEST_SIZE);

                        if (g_controlClient.SendPacket(Protocol::MSG_AUTH_REQUEST, (const char*)&authReq, sizeof(authReq))) {
                            if (waitReadable(ctrlSock, 3)) {
                                Protocol::PacketHeader respHeader = { (Protocol::MessageType)0, 0 };
                                if (g_controlClient.ReceiveExact((char*)&respHeader, sizeof(respHeader)) &&
                                    respHeader.type == Protocol::MSG_AUTH_RESPONSE &&
                                    respHeader.size == sizeof(Protocol::AuthResponsePayload)) {
                                    Protocol::AuthResponsePayload authResp = {0};
                                    if (g_controlClient.ReceiveExact((char*)&authResp, sizeof(authResp))) {
                                        authResp.message[sizeof(authResp.message) - 1] = '\0';
                                        bool serverChallengeOk = Crypto::ConstantTimeCompare(authResp.serverChallenge, chal.serverChallenge, 16);
                                        bool serverProofOk = Crypto::ConstantTimeCompare(authResp.serverProof, sessionMaterial.serverProof, Crypto::SHA256_DIGEST_SIZE);
                                        if (authResp.status == Protocol::AUTH_SUCCESS && serverChallengeOk && serverProofOk) {
                                            g_controlClient.SetSessionKey(sessionMaterial.controlKey,
                                                                          ControlEnvelope::DIR_CTRL_M2C,
                                                                          ControlEnvelope::DIR_CTRL_C2M);
                                            ctrlOk = true;
                                        } else if (authResp.status == Protocol::AUTH_SUCCESS) {
                                            authError = "Xác thực máy Client thất bại (nghi ngờ giả mạo máy chủ / sai serverProof)!";
                                            fatalAuthError = true;
                                        } else {
                                            authError = mapAuthError(authResp);
                                            fatalAuthError = isFatalAuthStatus(authResp.status);
                                        }
                                    }
                                }
                            } else {
                                authError = "Quá thời gian chờ phản hồi xác thực từ máy Client (Timeout 3s).";
                            }
                        }
                    }
                } else {
                    authError = "Phản hồi bắt tay xác thực từ máy Client không hợp lệ.";
                }
            }
        } else {
            authError = "Quá thời gian chờ thách thức xác thực từ máy Client (Timeout 3s).";
        }
        if (!ctrlOk) {
            g_controlClient.Close();
        }
    } else {
        authError = "Không thể kết nối tới cổng quản trị " + std::to_string(Protocol::PORT_CONTROL) + ".\n"
                    "- Đảm bảo ứng dụng Client đang được bật trên máy đích (" + ip + ").\n"
                    "- Kiểm tra tường lửa Windows Firewall không chặn cổng 8080.";
    }

    if (!ctrlOk) {
        sessionMaterial.Clear();
        outError = authError.empty() ? "Xác thực phiên trên cổng 8080 thất bại!" : authError;
        return fatalAuthError ? ConnectResult::AuthFatalError : ConnectResult::NetworkError;
    }

    // 2. Sau khi xác thực 2 chiều trên cổng 8080 thành công, kết nối RFB 5900 với mã hóa ChaCha20-Poly1305
    RfbClient::SetMediaEncryption(sessionMaterial.rfbKey, sessionMaterial.mediaToken);
    std::string rfbError = "";
    bool rfbOk = RfbClient::Connect(ip, Rfb::PORT_VNC, rfbError);
    if (!rfbOk) {
        sessionMaterial.Clear();
        RfbClient::ClearMediaEncryption();
        g_controlClient.Close();
        outError = "Kết nối màn hình RFB (Port 5900) thất bại: " + (rfbError.empty() ? "Không phản hồi" : rfbError) + "\n"
                   "Vui lòng kiểm tra cổng 5900 không bị tường lửa chặn.";
        return ConnectResult::NetworkError;
    }

    // 3. Kết nối kênh Audio (Port 8082) và gửi gói MSG_MEDIA_BIND mã hóa
    if (g_audioClient.Connect(ip, Protocol::PORT_AUDIO)) {
        g_audioClient.SetSessionKey(sessionMaterial.audioKey,
                                    ControlEnvelope::DIR_AUDIO_M2C,
                                    ControlEnvelope::DIR_AUDIO_C2M);
        if (!g_audioClient.SendPacket(Protocol::MSG_MEDIA_BIND,
                                      reinterpret_cast<const char*>(sessionMaterial.mediaToken),
                                      Crypto::KEY_SIZE)) {
            g_audioClient.Close();
        }
    }
    sessionMaterial.Clear();
    return ConnectResult::Success;
}

bool ConnectAll(const std::string& ip, std::string& outError) {
    return ConnectAllDetailed(ip, outError) == ConnectResult::Success;
}

void CloseAll() {
    RfbClient::Disconnect();
    RfbClient::ClearMediaEncryption();
    g_controlClient.Close();
    g_audioClient.Close();
}

void RunReconnectLoop(std::string ip) {
    CloseAll();
    DataReceiver::Stop();

    std::string lastErr = "";
    for (int attempt = 1; attempt <= MAX_RECONNECT_ATTEMPTS; ++attempt) {
        if (g_sessionEnding.load(std::memory_order_acquire)) {
            return;
        }

        RemoteWindow::NotifyReconnectProgress(attempt, MAX_RECONNECT_ATTEMPTS);

        lastErr.clear();
        ConnectResult res = ConnectAllDetailed(ip, lastErr);

        if (g_sessionEnding.load(std::memory_order_acquire)) {
            CloseAll();
            return;
        }

        if (res == ConnectResult::Success) {
            RfbClient::Start();
            if (!RfbClient::IsCompatibilityMode()) {
                DataReceiver::Start(&g_controlClient, &g_audioClient);
            }
            g_reconnectActive.store(false, std::memory_order_release);
            RemoteWindow::NotifyReconnectSuccess(RfbClient::GetServerWidth(), RfbClient::GetServerHeight());
            return;
        }

        if (res == ConnectResult::AuthFatalError) {
            g_reconnectActive.store(false, std::memory_order_release);
            RemoteWindow::NotifyReconnectFailed(lastErr);
            return;
        }

        if (attempt < MAX_RECONNECT_ATTEMPTS) {
            constexpr int STEP_MS = 100;
            for (int elapsed = 0; elapsed < RECONNECT_DELAY_MS; elapsed += STEP_MS) {
                if (g_sessionEnding.load(std::memory_order_acquire)) {
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(STEP_MS));
            }
        }
    }

    if (!g_sessionEnding.load(std::memory_order_acquire)) {
        g_reconnectActive.store(false, std::memory_order_release);
        std::string fullMsg = "Không thể kết nối lại tới máy Client sau " +
                              std::to_string(MAX_RECONNECT_ATTEMPTS) + " lần thử.";
        if (!lastErr.empty()) {
            fullMsg += "\n\nChi tiết: " + lastErr;
        }
        RemoteWindow::NotifyReconnectFailed(fullMsg);
    }
}

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE, LPSTR, int) {

    timeBeginPeriod(1);

    SetProcessDPIAware();

    HMODULE hComCtl = LoadLibraryA("comctl32.dll");
    if (hComCtl) {

        typedef void (WINAPI *INITPROC)(void);
        INITPROC pInit = (INITPROC)GetProcAddress(hComCtl, "InitCommonControls");
        if (pInit) pInit();
    }

    Network::Initialize();

    ULONG_PTR gdiToken;
    Gdiplus::GdiplusStartupInput gdiInput;
    Gdiplus::GdiplusStartup(&gdiToken, &gdiInput, NULL);

    while (true) {

        std::string targetIP = "";

        bool ok = ConnectWindow::Show(hInst, targetIP, [](const std::string& ip, std::string& outError) {

            return ConnectAll(ip, outError);
        });

        if (!ok || targetIP.empty()) {
            break;
        }

        g_sessionEnding.store(false, std::memory_order_release);
        g_reconnectActive.store(false, std::memory_order_release);
        g_activeTargetIP = targetIP;

        InputHandler::Initialize(&g_controlClient);

        AudioPlayer::Initialize(targetIP == "127.0.0.1");

        RemoteWindow::Create(hInst, &g_controlClient, RfbClient::GetServerWidth(), RfbClient::GetServerHeight());

        auto onAnyDisconnect = [](const std::string& /*reason*/) {
            if (g_sessionEnding.load(std::memory_order_acquire)) return;
            bool expected = false;
            if (g_reconnectActive.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
                RemoteWindow::NotifyConnectionLost();
            }
        };

        DataReceiver::SetDisconnectCallback(onAnyDisconnect);
        DataReceiver::SetRemoteDisconnectCallback([](const std::string& reason) {
            bool expected = false;
            if (!g_sessionEnding.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
                return;
            }
            g_reconnectActive.store(false, std::memory_order_release);
            g_controlClient.Close();
            g_audioClient.Close();
            RemoteWindow::NotifySessionTerminated(reason);
        });
        RfbClient::SetDisconnectCallback(onAnyDisconnect);

        RemoteWindow::SetReconnectCallbacks(
            []() {
                if (g_sessionEnding.load(std::memory_order_acquire)) return;
                if (g_reconnectThread.joinable()) {
                    g_reconnectThread.join();
                }
                g_reconnectThread = std::thread(RunReconnectLoop, g_activeTargetIP);
            },
            []() {
                g_sessionEnding.store(true, std::memory_order_release);
                g_controlClient.Close();
                g_audioClient.Close();
            }
        );

        RfbClient::Start();

        if (!RfbClient::IsCompatibilityMode()) {
            DataReceiver::Start(&g_controlClient, &g_audioClient);
        }

        MSG msg;

        while (GetMessageW(&msg, NULL, 0, 0)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        g_sessionEnding.store(true, std::memory_order_release);
        DataReceiver::SetDisconnectCallback(nullptr);
        DataReceiver::SetRemoteDisconnectCallback(nullptr);
        RfbClient::SetDisconnectCallback(nullptr);
        g_controlClient.Close();
        g_audioClient.Close();

        if (g_reconnectThread.joinable()) {
            g_reconnectThread.join();
        }
        g_reconnectActive.store(false, std::memory_order_release);

        CloseAll();

        DataReceiver::Stop();

        AudioPlayer::Cleanup();

        RemoteWindow::Cleanup();

        SetManagerSessionToken("");

    }

    Gdiplus::GdiplusShutdown(gdiToken);

    Network::Cleanup();

    if (hComCtl) FreeLibrary(hComCtl);

    timeEndPeriod(1);

    return 0;
}
