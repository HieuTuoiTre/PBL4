#pragma once

#include "../../Shared/RFB/RfbDefines.h"
#include "../../Shared/RFB/RfbMessages.h"
#include "../../Shared/RFB/KeySymMapping.h"
#include "../../Shared/Network.h"

#include <string>
#include <atomic>
#include <functional>

namespace RfbServer {

    using AuthValidator = std::function<bool(const std::string& peerIp)>;

    /**
     * @brief Cấu hình hàm ủy quyền cho kết nối RFB (mặc định kiểm tra SessionManager).
     */
    void SetAuthorizationValidator(AuthValidator validator);

    /**
     * @brief Cho phép/chặn chế độ VNC tương thích không mã hóa (SECURITY_NONE).
     *        Mặc định false (chỉ chấp nhận SECURITY_LANREMOTE_AEAD khi có khóa phiên 8080).
     */
    void SetAllowPlainVnc(bool allow);
    bool IsAllowPlainVnc();

    /**
     * @brief Ngắt kết nối client RFB hiện tại ngay lập tức.
     */
    void DisconnectClient();

    /**
     * @brief Trả về true nếu hiện đang có client RFB (cổng 5900) kết nối.
     */
    bool IsClientConnected();

    /**
     * @brief Starts the RFB 3.8 / VNC Server listening on the specified port (default 5900).
     * @param port TCP Port to listen on (default: 5900).
     * @param serverName Desktop name advertised in ServerInit message.
     * @return true if socket bound and listening successfully.
     */
    bool Start(int port = Rfb::PORT_VNC, const std::string& serverName = "PBL4 VNC Server");

    /**
     * @brief Stops the RFB Server, disconnects active clients, and releases resources.
     */
    void Stop();

    /**
     * @brief Returns the current TigerVNC State Machine state of the server session.
     */
    Rfb::RfbState GetState();

} // namespace RfbServer
