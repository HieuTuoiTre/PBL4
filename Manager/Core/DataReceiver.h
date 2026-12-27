#pragma once

#include "../../Shared/Network.h"
#include <functional>
#include <string>

namespace DataReceiver {

    using DisconnectCallback = std::function<void(const std::string& reason)>;

    void SetDisconnectCallback(DisconnectCallback cb);

    void SetRemoteDisconnectCallback(DisconnectCallback cb);

    void Start(TcpClient* controlClient, TcpClient* audioClient);

    void Stop();
}
