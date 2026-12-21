#include "Network.h"
#include "Protocol.h"
#include "ControlEnvelope.h"
#include <iostream>
#include <mstcpip.h>

namespace {
    // Hàm tối ưu hóa Socket nâng cao theo đúng thiết kế mục 7.2
    void ApplySocketOptimizations(SOCKET sock, int port) {
        if (sock == INVALID_SOCKET) return;

        // 1. Vô hiệu hóa thuật toán Nagle (TCP_NODELAY) để truyền sự kiện tức thời 0ms
        BOOL nodelay = TRUE;
        setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, (const char*)&nodelay, sizeof(nodelay));

        // 2. Phân cấp kích thước bộ đệm SO_SNDBUF & SO_RCVBUF theo từng kênh:
        //    - Kênh VNC (5900) & Video stream: 1MB (1024 * 1024) chống nghẽn buffer khi khung hình JPEG lớn ở 30 FPS
        //    - Kênh Audio (8082, 18082): 32KB (32 * 1024) đủ mượt khi Wi-Fi burst mà không tích tụ trễ lâu
        //    - Kênh Control (8080, 18080) & khác: 256KB (256 * 1024) đủ lớn cho file transfer và tối ưu chuột/phím
        int bufSize = 256 * 1024;
        if (port == 5900 || port == 18081) {
            bufSize = 2 * 1024 * 1024;
        } else if (port == Protocol::PORT_AUDIO || port == 18082) {
            bufSize = 32 * 1024;
        }
        setsockopt(sock, SOL_SOCKET, SO_SNDBUF, (const char*)&bufSize, sizeof(bufSize));
        setsockopt(sock, SOL_SOCKET, SO_RCVBUF, (const char*)&bufSize, sizeof(bufSize));

        // 3. Giữ kết nối & phát hiện đứt mạng ngầm (SO_KEEPALIVE & SIO_KEEPALIVE_VALS)
        BOOL keepAlive = TRUE;
        setsockopt(sock, SOL_SOCKET, SO_KEEPALIVE, (const char*)&keepAlive, sizeof(keepAlive));

        tcp_keepalive aliveSettings = {};
        aliveSettings.onoff = 1;
        aliveSettings.keepalivetime = 5000;     // 5s không có dữ liệu -> bắt đầu gửi probe
        aliveSettings.keepaliveinterval = 1000; // Gửi lại mỗi 1s nếu chưa có phản hồi
        DWORD bytesReturned = 0;
        WSAIoctl(sock, SIO_KEEPALIVE_VALS, &aliveSettings, sizeof(aliveSettings), NULL, 0, &bytesReturned, NULL, NULL);
    }

    // Helper gửi đủ chính xác số bytes được yêu cầu, chống mất gói và chống vòng lặp vô hạn
    bool SendExact(SOCKET sock, const char* data, int length) {
        if (sock == INVALID_SOCKET || !data || length <= 0) return (length == 0);
        int byteSent = 0;
        while (byteSent < length) {
            int result = send(sock, data + byteSent, length - byteSent, 0);
            if (result <= 0) {
                return false;
            }
            byteSent += result;
        }
        return true;
    }

    bool RecvExactRaw(SOCKET sock, char* buffer, int length) {
        if (sock == INVALID_SOCKET || (!buffer && length > 0) || length < 0) return false;
        int byteReceived = 0;
        while (byteReceived < length) {
            int result = recv(sock, buffer + byteReceived, length - byteReceived, 0);
            if (result <= 0) {
                return false;
            }
            byteReceived += result;
        }
        return true;
    }

    bool SendStreamEncryptedRaw(SOCKET sock, const uint8_t key[32], uint32_t dirTag, uint64_t& inOutSeq,
                                const char* data, int length) {
        if (sock == INVALID_SOCKET || !data || length <= 0) return (length == 0);
        if (static_cast<size_t>(length) + Crypto::ENCRYPTION_OVERHEAD > ControlEnvelope::MAX_CONTROL_PAYLOAD) {
            return false;
        }
        uint64_t seq = ++inOutSeq;
        uint8_t nonce[Crypto::NONCE_SIZE];
        ControlEnvelope::BuildCounterNonce(dirTag, seq, nonce);
        uint32_t cipherLen = static_cast<uint32_t>(static_cast<size_t>(length) + Crypto::ENCRYPTION_OVERHEAD);
        uint8_t lenAad[4] = {
            static_cast<uint8_t>(cipherLen & 0xFFu),
            static_cast<uint8_t>((cipherLen >> 8) & 0xFFu),
            static_cast<uint8_t>((cipherLen >> 16) & 0xFFu),
            static_cast<uint8_t>((cipherLen >> 24) & 0xFFu)
        };
        std::vector<uint8_t> cipher;
        if (!Crypto::EncryptWithAd(key, nonce, lenAad, sizeof(lenAad),
                                   reinterpret_cast<const uint8_t*>(data), static_cast<size_t>(length), cipher)) {
            return false;
        }
        if (!SendExact(sock, reinterpret_cast<const char*>(lenAad), sizeof(lenAad))) {
            return false;
        }
        return SendExact(sock, reinterpret_cast<const char*>(cipher.data()), static_cast<int>(cipher.size()));
    }

    bool RecvStreamEncryptedIntoBuffer(SOCKET sock, const uint8_t key[32], uint32_t expectedDir, uint64_t& inOutLastSeq,
                                       std::vector<uint8_t>& outPlain, size_t& outReadPos) {
        uint8_t lenBuf[4] = {0};
        if (!RecvExactRaw(sock, reinterpret_cast<char*>(lenBuf), 4)) return false;
        uint32_t cipherLen = static_cast<uint32_t>(lenBuf[0]) |
                             (static_cast<uint32_t>(lenBuf[1]) << 8) |
                             (static_cast<uint32_t>(lenBuf[2]) << 16) |
                             (static_cast<uint32_t>(lenBuf[3]) << 24);
        if (cipherLen < Crypto::ENCRYPTION_OVERHEAD || cipherLen > ControlEnvelope::MAX_CONTROL_PAYLOAD) {
            return false;
        }
        std::vector<uint8_t> cipher(cipherLen);
        if (!RecvExactRaw(sock, reinterpret_cast<char*>(cipher.data()), static_cast<int>(cipherLen))) {
            return false;
        }
        uint32_t dirTag = 0;
        uint64_t seq = 0;
        ControlEnvelope::ParseCounterNonce(cipher.data(), dirTag, seq);
        if (dirTag != expectedDir || seq == 0 || seq <= inOutLastSeq) {
            return false;
        }
        outPlain.clear();
        if (!Crypto::DecryptWithAd(key, lenBuf, sizeof(lenBuf), cipher.data(), cipher.size(), outPlain)) {
            return false;
        }
        inOutLastSeq = seq;
        outReadPos = 0;
        return true;
    }
}

//Network
bool Network::Initialize(){ 
    WSADATA wsadata;
    // Thêm "== 0" để so sánh. Nếu WSAStartup trả về 0 (thành công) thì hàm này sẽ return true.
    return WSAStartup(MAKEWORD(2,2), &wsadata) == 0;
}

void Network::Cleanup(){
    WSACleanup();
}

//Tcp server
TcpServer::TcpServer() {}

TcpServer::~TcpServer() {
    Close();
}

bool TcpServer::Start(int port){
    Close();
    serverPort = port;
    listenSocket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listenSocket == INVALID_SOCKET){
        return false;
    }

    // Cho phép tái sử dụng cổng ngay lập tức (tránh lỗi WSAEADDRINUSE khi khởi động lại Client nhanh)
    BOOL reuse = TRUE;
    setsockopt(listenSocket, SOL_SOCKET, SO_REUSEADDR, (const char*)&reuse, sizeof(reuse));

    sockaddr_in serverAddress;
    serverAddress.sin_family = AF_INET;             //use ipv4
    serverAddress.sin_addr.s_addr = INADDR_ANY;     //allow connection to any kind of ip (ethernet/lan)
    serverAddress.sin_port = htons(port);           //at port

    //actually create the socket at the address and the port
    //socket error is returned if the port is already in use
    if (bind(listenSocket, (sockaddr*)&serverAddress, sizeof(serverAddress)) == SOCKET_ERROR){
        Close();
        return false;
    }

    //SOMAXCONN allow multiple connection at the same time (view/audio/control)    
    int result = listen(listenSocket, SOMAXCONN);
    if (result == SOCKET_ERROR) {
        Close();
        return false;
    }
    return true;
}

bool TcpServer::AcceptConnection(int timeoutMs){
    if (listenSocket == INVALID_SOCKET){
        return false;
    }

    if (timeoutMs >= 0) {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(listenSocket, &fds);
        timeval tv;
        tv.tv_sec = timeoutMs / 1000;
        tv.tv_usec = (timeoutMs % 1000) * 1000;
        int result = select(0, &fds, NULL, NULL, &tv);
        if (result <= 0) {
            return false;
        }
    }

    if (clientSocket != INVALID_SOCKET) {
        CloseClient();
    }

    sockaddr_in clientAddr = {};
    int addrLen = sizeof(clientAddr);
    clientSocket = accept(listenSocket, (sockaddr*)&clientAddr, &addrLen);
    if (clientSocket == INVALID_SOCKET){
        return false;
    }

    char ipBuf[INET_ADDRSTRLEN] = {0};
    std::string resolvedIP = "127.0.0.1";
    if (inet_ntop(AF_INET, &clientAddr.sin_addr, ipBuf, sizeof(ipBuf))) {
        resolvedIP = ipBuf;
    }
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        clientIP = resolvedIP;
    }

    // Áp dụng bộ tham số tối ưu socket nâng cao (TCP_NODELAY, buffer kênh riêng, Keep-Alive)
    ApplySocketOptimizations(clientSocket, serverPort);
    return true;
}

std::string TcpServer::GetClientIP() const {
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        if (!clientIP.empty()) return clientIP;
    }
    SOCKET s = clientSocket.load();
    if (s == INVALID_SOCKET) return "";
    sockaddr_in addr = {};
    int len = sizeof(addr);
    if (getpeername(s, (sockaddr*)&addr, &len) == 0) {
        char ipBuf[INET_ADDRSTRLEN] = {0};
        if (inet_ntop(AF_INET, &addr.sin_addr, ipBuf, sizeof(ipBuf))) {
            return std::string(ipBuf);
        }
    }
    return "";
}

void TcpServer::Close(){
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        clientIP.clear();
    }
    ClearSessionKey();
    SOCKET sClient = clientSocket.exchange(INVALID_SOCKET);
    SOCKET sListen = listenSocket.exchange(INVALID_SOCKET);
    if (sClient != INVALID_SOCKET){
        shutdown(sClient, SD_BOTH);
        closesocket(sClient);
    }
    if (sListen != INVALID_SOCKET){
        closesocket(sListen);
    }
    std::lock_guard<std::mutex> lock(sendMutex);
}

void TcpServer::CloseClient(){
    {
        std::lock_guard<std::mutex> lock(stateMutex);
        clientIP.clear();
    }
    ClearSessionKey();
    SOCKET sClient = clientSocket.exchange(INVALID_SOCKET);
    if (sClient != INVALID_SOCKET){
        shutdown(sClient, SD_BOTH);
        closesocket(sClient);
    }
    std::lock_guard<std::mutex> lock(sendMutex);
}

bool TcpServer::SendPacket(Protocol::MessageType type, const char* payload, int payloadSize){
    // If session key is active, route all non-auth and non-envelope control packets through encryption
    if (m_hasSessionKey.load(std::memory_order_acquire) &&
        type != Protocol::MSG_AUTH_CHALLENGE &&
        type != Protocol::MSG_AUTH_REQUEST &&
        type != Protocol::MSG_AUTH_RESPONSE &&
        type != Protocol::MSG_ENCRYPTED_CONTROL) {
        return SendEncryptedPacket(type, payload, payloadSize);
    }

    // Khóa mutex trước để đảm bảo tính an toàn đa luồng, sau đó mới kiểm tra trạng thái socket
    std::lock_guard<std::mutex> lock(sendMutex);

    SOCKET s = clientSocket.load();
    if (s == INVALID_SOCKET){
        return false;
    }

    Protocol::PacketHeader header;
    header.type = type;
    header.size = payloadSize;

    if (!SendExact(s, (const char*)&header, sizeof(Protocol::PacketHeader))) {
        return false;
    }

    if (payloadSize > 0 && payload != nullptr){
        if (!SendExact(s, payload, payloadSize)) {
            return false;
        }
    }

    return true;
}

void TcpServer::EnableEncryptedStream(const uint8_t key[32], uint32_t sendDir, uint32_t recvDir) {
    std::lock_guard<std::mutex> sLock(sendMutex);
    std::lock_guard<std::mutex> rLock(recvMutex);
    std::lock_guard<std::mutex> stLock(stateMutex);
    std::memcpy(m_streamKey, key, 32);
    m_streamSendDir = sendDir;
    m_streamRecvDir = recvDir;
    m_streamSendSeq = 0;
    m_streamLastRecvSeq = 0;
    m_streamPlainBuf.clear();
    m_streamReadPos = 0;
    m_streamEncrypted.store(true, std::memory_order_release);
}

void TcpServer::DisableEncryptedStream() {
    std::lock_guard<std::mutex> stLock(stateMutex);
    m_streamEncrypted.store(false, std::memory_order_release);
    Crypto::SecureZero(m_streamKey, 32);
    m_streamSendSeq = 0;
    m_streamLastRecvSeq = 0;
    m_streamPlainBuf.clear();
    m_streamReadPos = 0;
}

bool TcpServer::SendRaw(const char* data, int length) {
    std::lock_guard<std::mutex> lock(sendMutex);
    SOCKET s = clientSocket.load();
    if (s == INVALID_SOCKET) {
        return false;
    }
    if (m_streamEncrypted.load(std::memory_order_acquire)) {
        uint8_t keyCopy[32];
        uint32_t dir = 0;
        uint64_t seq = 0;
        {
            std::lock_guard<std::mutex> stLock(stateMutex);
            std::memcpy(keyCopy, m_streamKey, 32);
            dir = m_streamSendDir;
            seq = m_streamSendSeq;
        }
        bool ok = SendStreamEncryptedRaw(s, keyCopy, dir, seq, data, length);
        {
            std::lock_guard<std::mutex> stLock(stateMutex);
            if (ok) m_streamSendSeq = seq;
        }
        Crypto::SecureZero(keyCopy, sizeof(keyCopy));
        return ok;
    }
    return SendExact(s, data, length);
}

bool TcpServer::SendEncryptedPacket(Protocol::MessageType type, const char* payload, int payloadSize) {
    std::lock_guard<std::mutex> lock(sendMutex);
    SOCKET s = clientSocket.load();
    if (s == INVALID_SOCKET) return false;

    uint8_t keyCopy[32];
    uint32_t dir = 0;
    uint64_t seq = 0;
    {
        std::lock_guard<std::mutex> stLock(stateMutex);
        if (!m_hasSessionKey.load(std::memory_order_acquire)) return false;
        std::memcpy(keyCopy, m_sessionKey, 32);
        dir = m_sendDir;
        seq = ++m_sendSeq;
    }

    std::vector<uint8_t> cipher;
    bool wrapped = ControlEnvelope::WrapPacketSequenced(keyCopy, dir, seq, type, payload, payloadSize, cipher);
    Crypto::SecureZero(keyCopy, sizeof(keyCopy));
    if (!wrapped) return false;

    Protocol::PacketHeader header;
    header.type = Protocol::MSG_ENCRYPTED_CONTROL;
    header.size = static_cast<uint32_t>(cipher.size());
    if (!SendExact(s, reinterpret_cast<const char*>(&header), sizeof(header))) return false;
    return SendExact(s, reinterpret_cast<const char*>(cipher.data()), static_cast<int>(cipher.size()));
}

bool TcpServer::UnwrapReceivedEncrypted(const uint8_t* cipherData, size_t cipherSize,
                                        Protocol::PacketHeader& outInnerHdr, std::vector<uint8_t>& outPlainPayload) {
    uint8_t keyCopy[32];
    uint32_t expectedDir = 0;
    uint64_t lastSeq = 0;
    {
        std::lock_guard<std::mutex> stLock(stateMutex);
        if (!m_hasSessionKey.load(std::memory_order_acquire)) return false;
        std::memcpy(keyCopy, m_sessionKey, 32);
        expectedDir = m_recvDir;
        lastSeq = m_lastRecvSeq;
    }
    bool ok = ControlEnvelope::UnwrapPacketSequenced(keyCopy, expectedDir, lastSeq,
                                                     cipherData, cipherSize, outInnerHdr, outPlainPayload);
    Crypto::SecureZero(keyCopy, sizeof(keyCopy));
    if (ok) {
        std::lock_guard<std::mutex> stLock(stateMutex);
        if (lastSeq > m_lastRecvSeq) m_lastRecvSeq = lastSeq;
    }
    return ok;
}

bool TcpServer::ReceiveExact(char* buffer, int length){
    if (length == 0) return true;
    if (length < 0 || !buffer) return false;
    std::lock_guard<std::mutex> rLock(recvMutex);
    SOCKET s = clientSocket.load();
    if (s == INVALID_SOCKET){
        return false;
    }

    if (m_streamEncrypted.load(std::memory_order_acquire)) {
        int copied = 0;
        while (copied < length) {
            if (m_streamReadPos < m_streamPlainBuf.size()) {
                size_t avail = m_streamPlainBuf.size() - m_streamReadPos;
                size_t take = (avail < static_cast<size_t>(length - copied)) ? avail : static_cast<size_t>(length - copied);
                std::memcpy(buffer + copied, m_streamPlainBuf.data() + m_streamReadPos, take);
                m_streamReadPos += take;
                copied += static_cast<int>(take);
                continue;
            }
            uint8_t keyCopy[32];
            uint32_t expectedDir = 0;
            uint64_t lastSeq = 0;
            {
                std::lock_guard<std::mutex> stLock(stateMutex);
                if (!m_streamEncrypted.load(std::memory_order_acquire)) return false;
                std::memcpy(keyCopy, m_streamKey, 32);
                expectedDir = m_streamRecvDir;
                lastSeq = m_streamLastRecvSeq;
            }
            bool ok = RecvStreamEncryptedIntoBuffer(s, keyCopy, expectedDir, lastSeq, m_streamPlainBuf, m_streamReadPos);
            Crypto::SecureZero(keyCopy, sizeof(keyCopy));
            if (!ok) return false;
            {
                std::lock_guard<std::mutex> stLock(stateMutex);
                m_streamLastRecvSeq = lastSeq;
            }
        }
        return true;
    }

    return RecvExactRaw(s, buffer, length);
}

//Tcp client
TcpClient::TcpClient(){}

TcpClient::~TcpClient(){
    Close();
}

bool TcpClient::Connect(const std::string& ip, int port){
    Close();

    connectSocket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (connectSocket == INVALID_SOCKET){
        return false;
    }

    sockaddr_in serverAddress;
    serverAddress.sin_family = AF_INET;
    serverAddress.sin_port = htons(port);

    if (inet_pton(AF_INET, ip.c_str(), &serverAddress.sin_addr) <= 0){
        Close();
        return false;
    }

    // Đặt socket sang chế độ Non-blocking để kiểm soát thời gian chờ (Timeout 4s)
    u_long nonBlocking = 1;
    ioctlsocket(connectSocket, FIONBIO, &nonBlocking);

    int connResult = connect(connectSocket, (sockaddr*)&serverAddress, sizeof(serverAddress));
    if (connResult == SOCKET_ERROR) {
        int err = WSAGetLastError();
        if (err == WSAEWOULDBLOCK) {
            fd_set writeFds, errFds;
            FD_ZERO(&writeFds); FD_SET(connectSocket, &writeFds);
            FD_ZERO(&errFds);   FD_SET(connectSocket, &errFds);

            timeval tv = { 4, 0 }; // Chờ tối đa 4 giây thay vì treo 21 giây
            int sel = select(0, NULL, &writeFds, &errFds, &tv);
            if (sel <= 0) {
                Close();
                return false;
            }

            int so_err = 0;
            int errLen = sizeof(so_err);
            getsockopt(connectSocket, SOL_SOCKET, SO_ERROR, (char*)&so_err, &errLen);
            if (so_err != 0) {
                Close();
                return false;
            }
        } else {
            Close();
            return false;
        }
    }

    // Trả lại chế độ Blocking thông thường để truyền nhận ổn định
    u_long blocking = 0;
    ioctlsocket(connectSocket, FIONBIO, &blocking);

    // Áp dụng bộ tham số tối ưu socket nâng cao (TCP_NODELAY, buffer kênh riêng, Keep-Alive)
    ApplySocketOptimizations(connectSocket, port);

    return true;
}

void TcpClient::Close(){
    ClearSessionKey();
    SOCKET s = connectSocket.exchange(INVALID_SOCKET);
    if (s != INVALID_SOCKET){
        shutdown(s, SD_BOTH);
        closesocket(s);
    }
    std::lock_guard<std::mutex> lock(sendMutex);
}

bool TcpClient::SendPacket(Protocol::MessageType type, const char* payload, int payloadSize){
    // If session key is active, route all non-auth and non-envelope control packets through encryption
    if (m_hasSessionKey.load(std::memory_order_acquire) &&
        type != Protocol::MSG_AUTH_CHALLENGE &&
        type != Protocol::MSG_AUTH_REQUEST &&
        type != Protocol::MSG_AUTH_RESPONSE &&
        type != Protocol::MSG_ENCRYPTED_CONTROL) {
        return SendEncryptedPacket(type, payload, payloadSize);
    }

    // Khóa mutex trước để đảm bảo tính an toàn đa luồng, sau đó mới kiểm tra trạng thái socket
    std::lock_guard<std::mutex> lock(sendMutex);

    SOCKET s = connectSocket.load();
    if (s == INVALID_SOCKET){
        return false;
    }

    Protocol::PacketHeader header;
    header.type = type;
    header.size = payloadSize;

    if (!SendExact(s, (const char*)&header, sizeof(Protocol::PacketHeader))) {
        return false;
    }

    if (payloadSize > 0 && payload != nullptr){
        if (!SendExact(s, payload, payloadSize)) {
            return false;
        }
    }

    return true;
}

void TcpClient::EnableEncryptedStream(const uint8_t key[32], uint32_t sendDir, uint32_t recvDir) {
    std::lock_guard<std::mutex> sLock(sendMutex);
    std::lock_guard<std::mutex> rLock(recvMutex);
    std::lock_guard<std::mutex> stLock(stateMutex);
    std::memcpy(m_streamKey, key, 32);
    m_streamSendDir = sendDir;
    m_streamRecvDir = recvDir;
    m_streamSendSeq = 0;
    m_streamLastRecvSeq = 0;
    m_streamPlainBuf.clear();
    m_streamReadPos = 0;
    m_streamEncrypted.store(true, std::memory_order_release);
}

void TcpClient::DisableEncryptedStream() {
    std::lock_guard<std::mutex> stLock(stateMutex);
    m_streamEncrypted.store(false, std::memory_order_release);
    Crypto::SecureZero(m_streamKey, 32);
    m_streamSendSeq = 0;
    m_streamLastRecvSeq = 0;
    m_streamPlainBuf.clear();
    m_streamReadPos = 0;
}

bool TcpClient::SendRaw(const char* data, int length) {
    std::lock_guard<std::mutex> lock(sendMutex);
    SOCKET s = connectSocket.load();
    if (s == INVALID_SOCKET) {
        return false;
    }
    if (m_streamEncrypted.load(std::memory_order_acquire)) {
        uint8_t keyCopy[32];
        uint32_t dir = 0;
        uint64_t seq = 0;
        {
            std::lock_guard<std::mutex> stLock(stateMutex);
            std::memcpy(keyCopy, m_streamKey, 32);
            dir = m_streamSendDir;
            seq = m_streamSendSeq;
        }
        bool ok = SendStreamEncryptedRaw(s, keyCopy, dir, seq, data, length);
        {
            std::lock_guard<std::mutex> stLock(stateMutex);
            if (ok) m_streamSendSeq = seq;
        }
        Crypto::SecureZero(keyCopy, sizeof(keyCopy));
        return ok;
    }
    return SendExact(s, data, length);
}

bool TcpClient::SendEncryptedPacket(Protocol::MessageType type, const char* payload, int payloadSize) {
    std::lock_guard<std::mutex> lock(sendMutex);
    SOCKET s = connectSocket.load();
    if (s == INVALID_SOCKET) return false;

    uint8_t keyCopy[32];
    uint32_t dir = 0;
    uint64_t seq = 0;
    {
        std::lock_guard<std::mutex> stLock(stateMutex);
        if (!m_hasSessionKey.load(std::memory_order_acquire)) return false;
        std::memcpy(keyCopy, m_sessionKey, 32);
        dir = m_sendDir;
        seq = ++m_sendSeq;
    }

    std::vector<uint8_t> cipher;
    bool wrapped = ControlEnvelope::WrapPacketSequenced(keyCopy, dir, seq, type, payload, payloadSize, cipher);
    Crypto::SecureZero(keyCopy, sizeof(keyCopy));
    if (!wrapped) return false;

    Protocol::PacketHeader header;
    header.type = Protocol::MSG_ENCRYPTED_CONTROL;
    header.size = static_cast<uint32_t>(cipher.size());
    if (!SendExact(s, reinterpret_cast<const char*>(&header), sizeof(header))) return false;
    return SendExact(s, reinterpret_cast<const char*>(cipher.data()), static_cast<int>(cipher.size()));
}

bool TcpClient::UnwrapReceivedEncrypted(const uint8_t* cipherData, size_t cipherSize,
                                        Protocol::PacketHeader& outInnerHdr, std::vector<uint8_t>& outPlainPayload) {
    uint8_t keyCopy[32];
    uint32_t expectedDir = 0;
    uint64_t lastSeq = 0;
    {
        std::lock_guard<std::mutex> stLock(stateMutex);
        if (!m_hasSessionKey.load(std::memory_order_acquire)) return false;
        std::memcpy(keyCopy, m_sessionKey, 32);
        expectedDir = m_recvDir;
        lastSeq = m_lastRecvSeq;
    }
    bool ok = ControlEnvelope::UnwrapPacketSequenced(keyCopy, expectedDir, lastSeq,
                                                     cipherData, cipherSize, outInnerHdr, outPlainPayload);
    Crypto::SecureZero(keyCopy, sizeof(keyCopy));
    if (ok) {
        std::lock_guard<std::mutex> stLock(stateMutex);
        if (lastSeq > m_lastRecvSeq) m_lastRecvSeq = lastSeq;
    }
    return ok;
}

bool TcpClient::ReceiveExact(char* buffer, int length){
    if (length == 0) return true;
    if (length < 0 || !buffer) return false;
    std::lock_guard<std::mutex> rLock(recvMutex);
    SOCKET s = connectSocket.load();
    if (s == INVALID_SOCKET){
        return false;
    }

    if (m_streamEncrypted.load(std::memory_order_acquire)) {
        int copied = 0;
        while (copied < length) {
            if (m_streamReadPos < m_streamPlainBuf.size()) {
                size_t avail = m_streamPlainBuf.size() - m_streamReadPos;
                size_t take = (avail < static_cast<size_t>(length - copied)) ? avail : static_cast<size_t>(length - copied);
                std::memcpy(buffer + copied, m_streamPlainBuf.data() + m_streamReadPos, take);
                m_streamReadPos += take;
                copied += static_cast<int>(take);
                continue;
            }
            uint8_t keyCopy[32];
            uint32_t expectedDir = 0;
            uint64_t lastSeq = 0;
            {
                std::lock_guard<std::mutex> stLock(stateMutex);
                if (!m_streamEncrypted.load(std::memory_order_acquire)) return false;
                std::memcpy(keyCopy, m_streamKey, 32);
                expectedDir = m_streamRecvDir;
                lastSeq = m_streamLastRecvSeq;
            }
            bool ok = RecvStreamEncryptedIntoBuffer(s, keyCopy, expectedDir, lastSeq, m_streamPlainBuf, m_streamReadPos);
            Crypto::SecureZero(keyCopy, sizeof(keyCopy));
            if (!ok) return false;
            {
                std::lock_guard<std::mutex> stLock(stateMutex);
                m_streamLastRecvSeq = lastSeq;
            }
        }
        return true;
    }

    return RecvExactRaw(s, buffer, length);
}