#pragma once

#include <winsock2.h>
#include <ws2tcpip.h>
#include <string>
#include <mutex>
#include <atomic>
#include <cstring>
#include <vector>
#include "Protocol.h"
#include "ControlEnvelope.h"

class Network{
    public:
        Network() = delete; //prevent empty network object

        static bool Initialize();
        static void Cleanup();
};  

//the host (controlled machine)
class TcpServer{
    private:
        // Sử dụng std::atomic để chống race condition khi đóng socket đa luồng
        std::atomic<SOCKET> listenSocket{INVALID_SOCKET};
        std::atomic<SOCKET> clientSocket{INVALID_SOCKET};
        int serverPort = 0;
        std::mutex sendMutex; // THÊM KHÓA CHO SERVER
        std::mutex recvMutex;
        mutable std::mutex stateMutex;
        uint8_t m_sessionKey[32] = {0};
        std::atomic<bool> m_hasSessionKey{false};
        uint32_t m_sendDir = ControlEnvelope::DIR_CTRL_C2M;
        uint32_t m_recvDir = ControlEnvelope::DIR_CTRL_M2C;
        uint64_t m_sendSeq = 0;
        uint64_t m_lastRecvSeq = 0;

        // Encrypted stream framing (for RFB TCP 5900)
        uint8_t m_streamKey[32] = {0};
        std::atomic<bool> m_streamEncrypted{false};
        uint32_t m_streamSendDir = ControlEnvelope::DIR_RFB_C2M;
        uint32_t m_streamRecvDir = ControlEnvelope::DIR_RFB_M2C;
        uint64_t m_streamSendSeq = 0;
        uint64_t m_streamLastRecvSeq = 0;
        std::vector<uint8_t> m_streamPlainBuf;
        size_t m_streamReadPos = 0;

        std::string clientIP = "";

    public:
        TcpServer();
        ~TcpServer();

        TcpServer(const TcpServer&) = delete;
        TcpServer& operator=(const TcpServer&) = delete;

        bool Start(int port);
        bool AcceptConnection(int timeoutMs = -1);
        void Close();
        void CloseClient();
        
        //a char = 1 byte, basically a stream of bytes
        //pointer is for memory efficency, not forcing the cpu to clone the data
        bool SendPacket(Protocol::MessageType type, const char* payload, int payloadSize);
        bool SendEncryptedPacket(Protocol::MessageType type, const char* payload, int payloadSize);
        bool UnwrapReceivedEncrypted(const uint8_t* cipherData, size_t cipherSize,
                                     Protocol::PacketHeader& outInnerHdr, std::vector<uint8_t>& outPlainPayload);
        bool SendRaw(const char* data, int length);
        bool ReceiveExact(char* buffer, int length);

        void SetSessionKey(const uint8_t key[32],
                           uint32_t sendDir = ControlEnvelope::DIR_CTRL_C2M,
                           uint32_t recvDir = ControlEnvelope::DIR_CTRL_M2C) {
            std::lock_guard<std::mutex> lock(stateMutex);
            std::memcpy(m_sessionKey, key, 32);
            m_sendDir = sendDir;
            m_recvDir = recvDir;
            m_sendSeq = 0;
            m_lastRecvSeq = 0;
            m_hasSessionKey.store(true, std::memory_order_release);
        }
        void ClearSessionKey() {
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                m_hasSessionKey.store(false, std::memory_order_release);
                Crypto::SecureZero(m_sessionKey, 32);
                m_sendSeq = 0;
                m_lastRecvSeq = 0;
            }
            DisableEncryptedStream();
        }
        bool HasSessionKey() const { return m_hasSessionKey.load(std::memory_order_acquire); }
        bool CopySessionKey(uint8_t outKey[32]) const {
            std::lock_guard<std::mutex> lock(stateMutex);
            if (!m_hasSessionKey.load(std::memory_order_acquire)) return false;
            std::memcpy(outKey, m_sessionKey, 32);
            return true;
        }

        void EnableEncryptedStream(const uint8_t key[32], uint32_t sendDir, uint32_t recvDir);
        void DisableEncryptedStream();
        bool IsEncryptedStream() const { return m_streamEncrypted.load(std::memory_order_acquire); }

        SOCKET GetClientSocket() const { return clientSocket.load(); }
        std::string GetClientIP() const;
};

//the client (control the machine)
class TcpClient{
    private:
        std::atomic<SOCKET> connectSocket{INVALID_SOCKET};
        std::mutex sendMutex; // THÊM KHÓA CHO CLIENT
        std::mutex recvMutex;
        mutable std::mutex stateMutex;
        uint8_t m_sessionKey[32] = {0};
        std::atomic<bool> m_hasSessionKey{false};
        uint32_t m_sendDir = ControlEnvelope::DIR_CTRL_M2C;
        uint32_t m_recvDir = ControlEnvelope::DIR_CTRL_C2M;
        uint64_t m_sendSeq = 0;
        uint64_t m_lastRecvSeq = 0;

        // Encrypted stream framing (for RFB TCP 5900)
        uint8_t m_streamKey[32] = {0};
        std::atomic<bool> m_streamEncrypted{false};
        uint32_t m_streamSendDir = ControlEnvelope::DIR_RFB_M2C;
        uint32_t m_streamRecvDir = ControlEnvelope::DIR_RFB_C2M;
        uint64_t m_streamSendSeq = 0;
        uint64_t m_streamLastRecvSeq = 0;
        std::vector<uint8_t> m_streamPlainBuf;
        size_t m_streamReadPos = 0;

    public:
        TcpClient();
        ~TcpClient();

        TcpClient(const TcpClient&) = delete;
        TcpClient& operator=(const TcpClient&) = delete;

        bool Connect(const std::string& ip, int port);
        void Close();
        
        bool SendPacket(Protocol::MessageType type, const char* payload, int payloadSize);
        bool SendEncryptedPacket(Protocol::MessageType type, const char* payload, int payloadSize);
        bool UnwrapReceivedEncrypted(const uint8_t* cipherData, size_t cipherSize,
                                     Protocol::PacketHeader& outInnerHdr, std::vector<uint8_t>& outPlainPayload);
        bool SendRaw(const char* data, int length);
        bool ReceiveExact(char* buffer, int length);

        void SetSessionKey(const uint8_t key[32],
                           uint32_t sendDir = ControlEnvelope::DIR_CTRL_M2C,
                           uint32_t recvDir = ControlEnvelope::DIR_CTRL_C2M) {
            std::lock_guard<std::mutex> lock(stateMutex);
            std::memcpy(m_sessionKey, key, 32);
            m_sendDir = sendDir;
            m_recvDir = recvDir;
            m_sendSeq = 0;
            m_lastRecvSeq = 0;
            m_hasSessionKey.store(true, std::memory_order_release);
        }
        void ClearSessionKey() {
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                m_hasSessionKey.store(false, std::memory_order_release);
                Crypto::SecureZero(m_sessionKey, 32);
                m_sendSeq = 0;
                m_lastRecvSeq = 0;
            }
            DisableEncryptedStream();
        }
        bool HasSessionKey() const { return m_hasSessionKey.load(std::memory_order_acquire); }
        bool CopySessionKey(uint8_t outKey[32]) const {
            std::lock_guard<std::mutex> lock(stateMutex);
            if (!m_hasSessionKey.load(std::memory_order_acquire)) return false;
            std::memcpy(outKey, m_sessionKey, 32);
            return true;
        }

        void EnableEncryptedStream(const uint8_t key[32], uint32_t sendDir, uint32_t recvDir);
        void DisableEncryptedStream();
        bool IsEncryptedStream() const { return m_streamEncrypted.load(std::memory_order_acquire); }

        SOCKET GetConnectSocket() const { return connectSocket.load(); }
};