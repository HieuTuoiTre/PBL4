#pragma once

#include "Protocol.h"
#include "Crypto.h"
#include <vector>
#include <cstdint>
#include <cstring>

namespace ControlEnvelope {

    constexpr size_t MIN_ENCRYPTED_SIZE = Crypto::NONCE_SIZE + sizeof(Protocol::PacketHeader) + Crypto::TAG_SIZE; // 12 + 5 + 16 = 33 bytes
    constexpr size_t MAX_CONTROL_PAYLOAD = 32 * 1024 * 1024; // 32 MB

    // Direction/channel tags embedded in the first 4 bytes of every 12-byte counter nonce
    constexpr uint32_t DIR_CTRL_M2C  = 0x434D3243u; // "CM2C"
    constexpr uint32_t DIR_CTRL_C2M  = 0x4343324Du; // "CC2M"
    constexpr uint32_t DIR_RFB_M2C   = 0x524D3243u; // "RM2C"
    constexpr uint32_t DIR_RFB_C2M   = 0x5243324Du; // "RC2M"
    constexpr uint32_t DIR_AUDIO_M2C = 0x414D3243u; // "AM2C"
    constexpr uint32_t DIR_AUDIO_C2M = 0x4143324Du; // "AC2M"

    inline void BuildCounterNonce(uint32_t dirTag, uint64_t seq, uint8_t outNonce[Crypto::NONCE_SIZE]) {
        outNonce[0] = static_cast<uint8_t>(dirTag & 0xFFu);
        outNonce[1] = static_cast<uint8_t>((dirTag >> 8) & 0xFFu);
        outNonce[2] = static_cast<uint8_t>((dirTag >> 16) & 0xFFu);
        outNonce[3] = static_cast<uint8_t>((dirTag >> 24) & 0xFFu);
        for (size_t i = 0; i < 8; ++i) {
            outNonce[4 + i] = static_cast<uint8_t>((seq >> (i * 8)) & 0xFFu);
        }
    }

    inline void ParseCounterNonce(const uint8_t nonce[Crypto::NONCE_SIZE], uint32_t& outDirTag, uint64_t& outSeq) {
        outDirTag = static_cast<uint32_t>(nonce[0]) |
                    (static_cast<uint32_t>(nonce[1]) << 8) |
                    (static_cast<uint32_t>(nonce[2]) << 16) |
                    (static_cast<uint32_t>(nonce[3]) << 24);
        outSeq = 0;
        for (size_t i = 0; i < 8; ++i) {
            outSeq |= (static_cast<uint64_t>(nonce[4 + i]) << (i * 8));
        }
    }

    // Encapsulate an inner control message with monotonic counter Nonce + outer PacketHeader AAD
    inline bool WrapPacketSequenced(const uint8_t sessionKey[32], uint32_t dirTag, uint64_t seq,
                                    Protocol::MessageType innerType,
                                    const char* innerPayload, int innerSize,
                                    std::vector<uint8_t>& outCipher) {
        if (!sessionKey || seq == 0 || innerSize < 0) return false;

        size_t plainSize = sizeof(Protocol::PacketHeader) + static_cast<size_t>(innerSize);
        if (plainSize + Crypto::ENCRYPTION_OVERHEAD > MAX_CONTROL_PAYLOAD) return false;

        std::vector<uint8_t> plain(plainSize);
        Protocol::PacketHeader innerHdr;
        innerHdr.type = innerType;
        innerHdr.size = static_cast<uint32_t>(innerSize);
        std::memcpy(plain.data(), &innerHdr, sizeof(innerHdr));

        if (innerSize > 0 && innerPayload != nullptr) {
            std::memcpy(plain.data() + sizeof(innerHdr), innerPayload, static_cast<size_t>(innerSize));
        }

        uint8_t nonce[Crypto::NONCE_SIZE];
        BuildCounterNonce(dirTag, seq, nonce);

        Protocol::PacketHeader outerHdr;
        outerHdr.type = Protocol::MSG_ENCRYPTED_CONTROL;
        outerHdr.size = static_cast<uint32_t>(plainSize + Crypto::ENCRYPTION_OVERHEAD);

        return Crypto::EncryptWithAd(sessionKey, nonce,
                                     reinterpret_cast<const uint8_t*>(&outerHdr), sizeof(outerHdr),
                                     plain.data(), plain.size(), outCipher);
    }

    // Unwrap and strictly verify direction, monotonic sequence number, AAD, and Poly1305 tag
    inline bool UnwrapPacketSequenced(const uint8_t sessionKey[32], uint32_t expectedDirTag, uint64_t& inOutLastRecvSeq,
                                      const uint8_t* cipherData, size_t cipherSize,
                                      Protocol::PacketHeader& outInnerHdr, std::vector<uint8_t>& outPlainPayload) {
        if (!sessionKey || !cipherData || cipherSize < MIN_ENCRYPTED_SIZE || cipherSize > MAX_CONTROL_PAYLOAD) {
            return false;
        }

        uint32_t dirTag = 0;
        uint64_t seq = 0;
        ParseCounterNonce(cipherData, dirTag, seq);
        if (dirTag != expectedDirTag || seq == 0 || seq <= inOutLastRecvSeq) {
            return false; // Direction mismatch, duplicate nonce, replay, or out-of-order packet
        }

        Protocol::PacketHeader outerHdr;
        outerHdr.type = Protocol::MSG_ENCRYPTED_CONTROL;
        outerHdr.size = static_cast<uint32_t>(cipherSize);

        std::vector<uint8_t> plain;
        if (!Crypto::DecryptWithAd(sessionKey,
                                   reinterpret_cast<const uint8_t*>(&outerHdr), sizeof(outerHdr),
                                   cipherData, cipherSize, plain)) {
            return false;
        }

        if (plain.size() < sizeof(Protocol::PacketHeader)) {
            return false;
        }

        std::memcpy(&outInnerHdr, plain.data(), sizeof(Protocol::PacketHeader));
        if (sizeof(Protocol::PacketHeader) + outInnerHdr.size != plain.size()) {
            return false;
        }

        if (outInnerHdr.size > 0) {
            outPlainPayload.assign(plain.begin() + sizeof(Protocol::PacketHeader), plain.end());
        } else {
            outPlainPayload.clear();
        }

        inOutLastRecvSeq = seq;
        return true;
    }

    // Encapsulate an inner control message into a MSG_ENCRYPTED_CONTROL packet
    inline bool WrapPacket(const uint8_t sessionKey[32], Protocol::MessageType innerType,
                           const char* innerPayload, int innerSize,
                           std::vector<uint8_t>& outCipher) {
        if (!sessionKey || innerSize < 0) return false;

        // 1. Pack Plaintext: [inner PacketHeader (5B)] + [innerPayload]
        size_t plainSize = sizeof(Protocol::PacketHeader) + innerSize;
        std::vector<uint8_t> plain(plainSize);

        Protocol::PacketHeader innerHdr;
        innerHdr.type = innerType;
        innerHdr.size = (uint32_t)innerSize;
        std::memcpy(plain.data(), &innerHdr, sizeof(innerHdr));

        if (innerSize > 0 && innerPayload != nullptr) {
            std::memcpy(plain.data() + sizeof(innerHdr), innerPayload, innerSize);
        }

        // 2. Encrypt: [12B Nonce] + [Ciphertext] + [16B Poly1305 Tag]
        return Crypto::Encrypt(sessionKey, plain.data(), plain.size(), outCipher);
    }

    // Unwrap a received MSG_ENCRYPTED_CONTROL payload into inner header and payload
    inline bool UnwrapPacket(const uint8_t sessionKey[32], const uint8_t* cipherData, size_t cipherSize,
                             Protocol::PacketHeader& outInnerHdr, std::vector<uint8_t>& outPlainPayload) {
        if (!sessionKey || !cipherData || cipherSize < MIN_ENCRYPTED_SIZE || cipherSize > MAX_CONTROL_PAYLOAD) {
            return false;
        }

        std::vector<uint8_t> plain;
        if (!Crypto::Decrypt(sessionKey, cipherData, cipherSize, plain)) {
            return false; // Authentication tag mismatch or corrupted data
        }

        if (plain.size() < sizeof(Protocol::PacketHeader)) {
            return false;
        }

        std::memcpy(&outInnerHdr, plain.data(), sizeof(Protocol::PacketHeader));
        if (sizeof(Protocol::PacketHeader) + outInnerHdr.size != plain.size()) {
            return false; // Payload size tampering or truncation
        }

        if (outInnerHdr.size > 0) {
            outPlainPayload.assign(plain.begin() + sizeof(Protocol::PacketHeader), plain.end());
        } else {
            outPlainPayload.clear();
        }

        return true;
    }

    // Template helper to send an encrypted control packet over any socket (TcpClient or TcpServer)
    template <typename SocketT>
    inline bool SendEncryptedPacket(SocketT* sock, const uint8_t sessionKey[32],
                                   Protocol::MessageType innerType, const char* innerPayload, int innerSize) {
        if (!sock || !sessionKey) return false;

        std::vector<uint8_t> cipher;
        if (!WrapPacket(sessionKey, innerType, innerPayload, innerSize, cipher)) {
            return false;
        }

        return sock->SendPacket(Protocol::MSG_ENCRYPTED_CONTROL, (const char*)cipher.data(), (int)cipher.size());
    }
}
