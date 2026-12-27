#pragma once

#include <zlib.h>
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <limits>
#include <vector>

namespace Rfb {

    constexpr size_t TIGHT_MIN_TO_COMPRESS = 12;

    constexpr uint8_t TIGHT_FILTER_COPY     = 0;
    constexpr uint8_t TIGHT_FILTER_PALETTE  = 1;
    constexpr uint8_t TIGHT_FILTER_GRADIENT = 2;

    /**
     * @brief RAII decoder for RFB Tight Encoding (RFC 6143 / TightVNC / TigerVNC).
     *        Manages 4 persistent zlib inflate streams with reset mask support and
     *        implements Copy, Palette (1-bit / 8-bit), and Gradient 24-bit filters.
     */
    class TightDecoder {
    public:
        TightDecoder() {
            std::memset(m_streams, 0, sizeof(m_streams));
            std::memset(m_initialized, 0, sizeof(m_initialized));
        }

        TightDecoder(const TightDecoder&) = delete;
        TightDecoder& operator=(const TightDecoder&) = delete;

        ~TightDecoder() {
            for (int i = 0; i < 4; ++i) {
                if (m_initialized[i]) {
                    inflateEnd(&m_streams[i]);
                    m_initialized[i] = false;
                }
            }
        }

        bool ResetStream(int streamId) {
            if (streamId < 0 || streamId >= 4) return false;
            if (!m_initialized[streamId]) return true;
            return inflateReset(&m_streams[streamId]) == Z_OK;
        }

        bool ApplyResetMask(uint8_t compCtrl) {
            for (int s = 0; s < 4; ++s) {
                if ((compCtrl & (1u << s)) != 0) {
                    if (!ResetStream(s)) return false;
                }
            }
            return true;
        }

        bool InflateStream(int streamId, const uint8_t* inData, size_t inLen,
                           uint8_t* outData, size_t expectedOutLen) {
            if (streamId < 0 || streamId >= 4 || !inData || !outData) return false;
            if (inLen == 0 || expectedOutLen == 0) return false;
            if (inLen > static_cast<size_t>(std::numeric_limits<uInt>::max()) ||
                expectedOutLen > static_cast<size_t>(std::numeric_limits<uInt>::max())) {
                return false;
            }

            z_stream& strm = m_streams[streamId];
            if (!m_initialized[streamId]) {
                std::memset(&strm, 0, sizeof(strm));
                if (inflateInit(&strm) != Z_OK) {
                    return false;
                }
                m_initialized[streamId] = true;
            }

            strm.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(inData));
            strm.avail_in = static_cast<uInt>(inLen);
            strm.next_out = reinterpret_cast<Bytef*>(outData);
            strm.avail_out = static_cast<uInt>(expectedOutLen);

            int ret = inflate(&strm, Z_SYNC_FLUSH);
            if (ret != Z_OK && ret != Z_STREAM_END) {
                return false;
            }
            if (strm.avail_out != 0) {
                return false;
            }

            // Drain trailing sync-flush marker bytes without allowing unexpected extra output.
            if (ret == Z_OK && strm.avail_in > 0) {
                uint8_t dummy = 0;
                strm.next_out = reinterpret_cast<Bytef*>(&dummy);
                strm.avail_out = 1;
                int drainRet = inflate(&strm, Z_SYNC_FLUSH);
                if (drainRet != Z_OK && drainRet != Z_STREAM_END && drainRet != Z_BUF_ERROR) {
                    return false;
                }
                if (strm.avail_out == 0) {
                    return false;
                }
            }

            return true;
        }

        static inline uint32_t RgbToBgra32(uint8_t r, uint8_t g, uint8_t b) {
            return 0xFF000000u |
                   (static_cast<uint32_t>(r) << 16) |
                   (static_cast<uint32_t>(g) << 8) |
                   static_cast<uint32_t>(b);
        }

        static bool DecodeCopy24(const uint8_t* rgbData, size_t rgbBytes,
                                 uint16_t rw, uint16_t rh, uint32_t* outBgra) {
            if (!rgbData || !outBgra || rw == 0 || rh == 0) return false;
            size_t pixelCount = static_cast<size_t>(rw) * static_cast<size_t>(rh);
            if (rgbBytes != pixelCount * 3) return false;

            for (size_t i = 0; i < pixelCount; ++i) {
                size_t p = i * 3;
                outBgra[i] = RgbToBgra32(rgbData[p], rgbData[p + 1], rgbData[p + 2]);
            }
            return true;
        }

        static bool DecodePalette24(const uint8_t* idxData, size_t idxBytes,
                                    const uint32_t* palette, int numColors,
                                    uint16_t rw, uint16_t rh, uint32_t* outBgra) {
            if (!idxData || !palette || !outBgra || rw == 0 || rh == 0) return false;
            if (numColors < 1 || numColors > 256) return false;

            if (numColors <= 2) {
                size_t rowBytes = (static_cast<size_t>(rw) + 7) / 8;
                if (idxBytes != rowBytes * static_cast<size_t>(rh)) return false;

                for (uint16_t y = 0; y < rh; ++y) {
                    const uint8_t* rowPtr = idxData + static_cast<size_t>(y) * rowBytes;
                    uint32_t* dstRow = outBgra + static_cast<size_t>(y) * rw;
                    for (uint16_t x = 0; x < rw; ++x) {
                        uint8_t bit = (rowPtr[x >> 3] >> (7 - (x & 7))) & 1u;
                        dstRow[x] = palette[(bit < static_cast<uint32_t>(numColors)) ? bit : 0];
                    }
                }
                return true;
            }

            size_t pixelCount = static_cast<size_t>(rw) * static_cast<size_t>(rh);
            if (idxBytes != pixelCount) return false;

            for (size_t i = 0; i < pixelCount; ++i) {
                uint8_t idx = idxData[i];
                outBgra[i] = palette[(static_cast<int>(idx) < numColors) ? idx : 0];
            }
            return true;
        }

        static bool DecodeGradient24(const uint8_t* diffData, size_t diffBytes,
                                     uint16_t rw, uint16_t rh, uint32_t* outBgra) {
            if (!diffData || !outBgra || rw == 0 || rh == 0) return false;
            size_t pixelCount = static_cast<size_t>(rw) * static_cast<size_t>(rh);
            if (diffBytes != pixelCount * 3) return false;

            size_t rowStride = static_cast<size_t>(rw) * 3;
            std::vector<uint8_t> prevRow(rowStride, 0);
            std::vector<uint8_t> curRow(rowStride, 0);

            for (uint16_t y = 0; y < rh; ++y) {
                size_t rowOffset = static_cast<size_t>(y) * rw;
                for (uint16_t x = 0; x < rw; ++x) {
                    size_t px = static_cast<size_t>(x) * 3;
                    size_t dBase = (rowOffset + x) * 3;
                    for (int c = 0; c < 3; ++c) {
                        int left = (x > 0) ? static_cast<int>(curRow[px - 3 + c]) : 0;
                        int up = (y > 0) ? static_cast<int>(prevRow[px + c]) : 0;
                        int upLeft = (x > 0 && y > 0) ? static_cast<int>(prevRow[px - 3 + c]) : 0;
                        int est = left + up - upLeft;
                        if (est < 0) est = 0;
                        else if (est > 255) est = 255;
                        curRow[px + c] = static_cast<uint8_t>((est + static_cast<int>(diffData[dBase + c])) & 0xFF);
                    }
                    outBgra[rowOffset + x] = RgbToBgra32(curRow[px], curRow[px + 1], curRow[px + 2]);
                }
                prevRow.swap(curRow);
            }
            return true;
        }

    private:
        z_stream m_streams[4];
        bool m_initialized[4];
    };

} // namespace Rfb
