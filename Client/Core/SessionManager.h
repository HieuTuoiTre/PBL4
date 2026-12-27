#pragma once

#include "../../Shared/Protocol.h"
#include "StatusOverlay.h"
#include "ConnectionAlert.h"
#include <string>
#include <cstdint>

namespace SessionManager {
    struct MediaBinding {
        std::string peerIp;
        uint8_t rfbKey[32] = {0};
        uint8_t audioKey[32] = {0};
        uint8_t mediaToken[32] = {0};
        bool hasKeys = false;
    };

    // Hàm mở server chờ Manager kết nối tới (cổng cơ sở basePort, mặc định 8080)
    void StartServer(int basePort = Protocol::PORT_CONTROL);
    
    // Hàm đóng kết nối và dọn dẹp
    void Stop();

    // Ngắt phiên điều khiển hiện tại ngay lập tức (từ phía Client / TrayIcon)
    void DisconnectCurrentSession(const std::string& reason = "Disconnected by Client user");

    // Cấu hình token xác thực phiên
    void SetExpectedToken(const std::string& token);
    std::string GetExpectedToken();

    // Sinh mã PIN ngẫu nhiên (mặc định 8 ký tự chữ+số khó nhầm lẫn bằng CSPRNG)
    std::string GenerateNewPin(int length = 8, bool alphanumeric = true);

    // Quản lý cấp quyền và liên kết khóa phiên cho cổng RFB 5900 & Audio 8082
    bool IsPeerAuthorized(const std::string& ip);
    void AuthorizePeer(const std::string& ip, uint64_t durationMs = 30000);
    void RevokeAuthorizedPeer();
    bool GetActiveMediaBinding(const std::string& peerIp, MediaBinding& outBinding);
    bool TryConsumeRfbSlot(const std::string& peerIp);
    void ReleaseRfbSlot();

    // Quyền riêng tư & kiểm soát phía Client
    void SetRequireUserConsent(bool enable);
    bool IsRequireUserConsent();
    void SetAllowAudio(bool enable);
    bool IsAllowAudio();
    void SetAllowClipboard(bool enable);
    bool IsAllowClipboard();
    void SetAllowPlainVncCompat(bool enable);
    bool IsAllowPlainVncCompat();
    void SetAllowRemoteControl(bool enable, const std::string& source = "client");
    bool IsAllowRemoteControl();
    void RecordRejectedInput(const std::string& kind);
    uint64_t GetRejectedInputCount();
    void ResetRejectedInputCount();

    // Nhật ký kiểm toán phiên điều khiển (Client_audit.log)
    void LogAuditEvent(const std::string& eventType, const std::string& detail);

    // Correlation / Session ID cho việc truy vết nhật ký (N-2)
    std::string GetCurrentSessionId();

    // Kiểm tra trạng thái kết nối phiên
    bool IsConnected();

    // Gửi dữ liệu clipboard văn bản sang Manager
    bool SendClipboardText(const std::string& text);
}
