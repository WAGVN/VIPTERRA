/**
 * @file NetworkManager.cpp
 * @brief 跨平台非阻塞 UDP 多人联机网络系统、64 位滑动 SACK、64KB 分片重组与延迟补偿实现
 */

#include "vipterra/net/NetworkManager.h"
#include "vipterra/core/Log.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <random>

namespace vipterra {

// ============================================================================
// 二进制流读写工具
// ============================================================================

void ByteWriter::WriteU8(std::uint8_t v) { m_buf.push_back(v); }
void ByteWriter::WriteU16(std::uint16_t v) {
    m_buf.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    m_buf.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
}
void ByteWriter::WriteU32(std::uint32_t v) {
    for (int i = 0; i < 4; ++i) m_buf.push_back(static_cast<std::uint8_t>((v >> (i * 8)) & 0xFFu));
}
void ByteWriter::WriteI32(std::int32_t v) { WriteU32(static_cast<std::uint32_t>(v)); }
void ByteWriter::WriteF32(float v) {
    std::uint32_t raw = 0;
    std::memcpy(&raw, &v, 4);
    WriteU32(raw);
}
void ByteWriter::WriteF64(double v) {
    std::uint64_t raw = 0;
    std::memcpy(&raw, &v, 8);
    WriteU32(static_cast<std::uint32_t>(raw & 0xFFFFFFFFULL));
    WriteU32(static_cast<std::uint32_t>(raw >> 32));
}
void ByteWriter::WriteVec3(const Vec3& v) { WriteF32(v.x); WriteF32(v.y); WriteF32(v.z); }
void ByteWriter::WriteQuat(const Quat& q) { WriteF32(q.w); WriteF32(q.x); WriteF32(q.y); WriteF32(q.z); }
void ByteWriter::WriteString(const std::string& s) {
    const std::uint16_t len = static_cast<std::uint16_t>(std::min<std::size_t>(s.size(), 65535u));
    WriteU16(len);
    WriteBytes(reinterpret_cast<const std::uint8_t*>(s.data()), len);
}
void ByteWriter::WriteBytes(const std::uint8_t* data, std::size_t size) {
    if (data && size > 0) m_buf.insert(m_buf.end(), data, data + size);
}

bool ByteReader::ReadU8(std::uint8_t& v) {
    if (Remaining() < 1) return false;
    v = m_data[m_offset++];
    return true;
}
bool ByteReader::ReadU16(std::uint16_t& v) {
    if (Remaining() < 2) return false;
    v = static_cast<std::uint16_t>(m_data[m_offset]) | (static_cast<std::uint16_t>(m_data[m_offset + 1]) << 8);
    m_offset += 2;
    return true;
}
bool ByteReader::ReadU32(std::uint32_t& v) {
    if (Remaining() < 4) return false;
    v = static_cast<std::uint32_t>(m_data[m_offset])
      | (static_cast<std::uint32_t>(m_data[m_offset + 1]) << 8)
      | (static_cast<std::uint32_t>(m_data[m_offset + 2]) << 16)
      | (static_cast<std::uint32_t>(m_data[m_offset + 3]) << 24);
    m_offset += 4;
    return true;
}
bool ByteReader::ReadI32(std::int32_t& v) {
    std::uint32_t u = 0;
    if (!ReadU32(u)) return false;
    v = static_cast<std::int32_t>(u);
    return true;
}
bool ByteReader::ReadF32(float& v) {
    std::uint32_t u = 0;
    if (!ReadU32(u)) return false;
    std::memcpy(&v, &u, 4);
    return true;
}
bool ByteReader::ReadF64(double& v) {
    std::uint32_t lo = 0, hi = 0;
    if (!ReadU32(lo) || !ReadU32(hi)) return false;
    const std::uint64_t raw = static_cast<std::uint64_t>(lo) | (static_cast<std::uint64_t>(hi) << 32);
    std::memcpy(&v, &raw, 8);
    return true;
}
bool ByteReader::ReadVec3(Vec3& v) { return ReadF32(v.x) && ReadF32(v.y) && ReadF32(v.z); }
bool ByteReader::ReadQuat(Quat& q) { return ReadF32(q.w) && ReadF32(q.x) && ReadF32(q.y) && ReadF32(q.z); }
bool ByteReader::ReadString(std::string& s) {
    std::uint16_t len = 0;
    if (!ReadU16(len) || Remaining() < len) return false;
    s.assign(reinterpret_cast<const char*>(m_data + m_offset), len);
    m_offset += len;
    return true;
}
bool ByteReader::ReadBytes(std::uint8_t* outData, std::size_t size) {
    if (Remaining() < size) return false;
    if (size > 0 && outData) std::memcpy(outData, m_data + m_offset, size);
    m_offset += size;
    return true;
}

// ============================================================================
// UDP 'VTNT' v2 协议与 64 槽位可靠 SACK 传输层
// ============================================================================

namespace {

constexpr std::uint32_t kProtoMagic = 0x544E5456u; // 'VTNT'
constexpr std::uint8_t kProtoVersion = 3u;
constexpr std::size_t kWireHeaderSize = 40u;
constexpr std::size_t kMaxMtuFragmentPayload = 1100u;
constexpr std::size_t kMaxReassembledBytes = 65536u;
constexpr std::size_t kMaxFragmentsPerMsg = 64u;
constexpr std::size_t kReliableWindowSize = 64u;
constexpr std::size_t kMaxPendingFragMsgsPerPeer = 16u;
constexpr std::size_t kMaxQueuedEvents = 2048u;
constexpr std::uint32_t kMaxRetransmitCount = 12u;
constexpr std::size_t kAeadOverheadBytes = 28u; // 4B senderSalt + 8B packetNonce + 16B Poly1305 tag

constexpr std::uint8_t kFlagFragmented = 1u << 0;
constexpr std::uint8_t kFlagHasAck     = 1u << 1;
constexpr std::uint8_t kFlagEncrypted  = 1u << 2;

enum class WireMsgType : std::uint8_t {
    ConnectReq           = 1,
    ConnectAccept        = 2,
    Disconnect           = 3,
    Heartbeat            = 4,
    Unreliable           = 5,
    Reliable             = 6,
    AckOnly              = 7,
    ConnectChallenge     = 8,
    ConnectChallengeResp = 9
};

// 显式小端编解码的 40 字节协议头（含 64 位 SACK、64 位 sessionToken 与 CRC32）
struct WireHeader {
    std::uint32_t magic = kProtoMagic;
    std::uint8_t version = kProtoVersion;
    std::uint8_t type = 0;
    std::uint8_t flags = 0;
    std::uint16_t seq = 0;
    std::uint16_t cumAck = 0;
    std::uint8_t fragIdx = 0;
    std::uint8_t fragCount = 0;
    std::uint64_t sackBits = 0;
    std::uint32_t fragMsgId = 0;
    std::uint16_t payloadLen = 0;
    std::uint16_t reserved = 0;
    std::uint64_t sessionToken = 0;
    std::uint32_t crc32 = 0;
};

inline void WriteLE16(std::uint8_t* p, std::uint16_t v) noexcept {
    p[0] = static_cast<std::uint8_t>(v & 0xFFu);
    p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
}
inline void WriteLE32(std::uint8_t* p, std::uint32_t v) noexcept {
    p[0] = static_cast<std::uint8_t>(v & 0xFFu);
    p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<std::uint8_t>((v >> 24) & 0xFFu);
}
inline void WriteLE64(std::uint8_t* p, std::uint64_t v) noexcept {
    for (int i = 0; i < 8; ++i) p[i] = static_cast<std::uint8_t>((v >> (i * 8)) & 0xFFu);
}

inline std::uint16_t ReadLE16(const std::uint8_t* p) noexcept {
    return static_cast<std::uint16_t>(p[0]) | (static_cast<std::uint16_t>(p[1]) << 8);
}
inline std::uint32_t ReadLE32(const std::uint8_t* p) noexcept {
    return static_cast<std::uint32_t>(p[0])
         | (static_cast<std::uint32_t>(p[1]) << 8)
         | (static_cast<std::uint32_t>(p[2]) << 16)
         | (static_cast<std::uint32_t>(p[3]) << 24);
}
inline std::uint64_t ReadLE64(const std::uint8_t* p) noexcept {
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= (static_cast<std::uint64_t>(p[i]) << (i * 8));
    return v;
}

// IEEE 802.3 CRC32 查表（启动一次性初始化，单包校验仅数微秒）
std::uint32_t ComputeCrc32(const std::uint8_t* data, std::size_t size) noexcept {
    static const std::array<std::uint32_t, 256> kTable = []() {
        std::array<std::uint32_t, 256> t{};
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            t[i] = c;
        }
        return t;
    }();
    std::uint32_t crc = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < size; ++i) {
        crc = kTable[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

// RFC 8439 ChaCha20-Poly1305 AEAD 纯 C++17 自研实现（零第三方依赖）
inline std::uint32_t RotL32(std::uint32_t x, int n) noexcept {
    return (x << n) | (x >> (32 - n));
}

inline void ChaChaQuarterRound(std::uint32_t& a, std::uint32_t& b, std::uint32_t& c, std::uint32_t& d) noexcept {
    a += b; d = RotL32(d ^ a, 16);
    c += d; b = RotL32(b ^ c, 12);
    a += b; d = RotL32(d ^ a, 8);
    c += d; b = RotL32(b ^ c, 7);
}

void ChaCha20Block(const std::uint8_t key[32], std::uint32_t counter, const std::uint8_t nonce[12], std::uint8_t out[64]) noexcept {
    static constexpr std::uint32_t kConst[4] = {0x61707865u, 0x3320646eu, 0x79622d32u, 0x6b206574u};
    std::uint32_t st[16];
    for (int i = 0; i < 4; ++i) st[i] = kConst[i];
    for (int i = 0; i < 8; ++i) st[4 + i] = ReadLE32(key + i * 4);
    st[12] = counter;
    for (int i = 0; i < 3; ++i) st[13 + i] = ReadLE32(nonce + i * 4);

    std::uint32_t x[16];
    std::memcpy(x, st, sizeof(x));
    for (int i = 0; i < 10; ++i) {
        ChaChaQuarterRound(x[0], x[4], x[8],  x[12]);
        ChaChaQuarterRound(x[1], x[5], x[9],  x[13]);
        ChaChaQuarterRound(x[2], x[6], x[10], x[14]);
        ChaChaQuarterRound(x[3], x[7], x[11], x[15]);
        ChaChaQuarterRound(x[0], x[5], x[10], x[15]);
        ChaChaQuarterRound(x[1], x[6], x[11], x[12]);
        ChaChaQuarterRound(x[2], x[7], x[8],  x[13]);
        ChaChaQuarterRound(x[3], x[4], x[9],  x[14]);
    }
    for (int i = 0; i < 16; ++i) {
        WriteLE32(out + i * 4, x[i] + st[i]);
    }
}

void ChaCha20Xor(const std::uint8_t key[32], std::uint32_t counter, const std::uint8_t nonce[12],
                 const std::uint8_t* in, std::uint8_t* out, std::size_t len) noexcept {
    std::uint8_t block[64]{};
    std::size_t off = 0;
    while (off < len) {
        ChaCha20Block(key, counter++, nonce, block);
        const std::size_t chunk = std::min<std::size_t>(64u, len - off);
        for (std::size_t i = 0; i < chunk; ++i) {
            out[off + i] = in[off + i] ^ block[i];
        }
        off += chunk;
    }
}

void Poly1305Mac(const std::uint8_t otk[32], const std::uint8_t* aad, std::size_t aadLen,
                 const std::uint8_t* ct, std::size_t ctLen, std::uint8_t outTag[16]) noexcept {
    // 采用经典 Donna 26-bit 5-limb 模 2^130-5 算术
    const std::uint32_t r0 =  ReadLE32(otk + 0)       & 0x03FFFFFFu;
    const std::uint32_t r1 = (ReadLE32(otk + 3) >> 2) & 0x03FFFF03u;
    const std::uint32_t r2 = (ReadLE32(otk + 6) >> 4) & 0x03FFC0FFu;
    const std::uint32_t r3 = (ReadLE32(otk + 9) >> 6) & 0x03F03FFFu;
    const std::uint32_t r4 = (ReadLE32(otk + 12) >> 8) & 0x000FFFFFu;

    const std::uint32_t s1 = r1 * 5u, s2 = r2 * 5u, s3 = r3 * 5u, s4 = r4 * 5u;
    std::uint32_t h0 = 0, h1 = 0, h2 = 0, h3 = 0, h4 = 0;

    auto feedBlock = [&](const std::uint8_t* blk, std::size_t len) noexcept {
        std::uint8_t padded[17]{};
        std::memcpy(padded, blk, len);
        padded[len] = 1u;

        h0 += ReadLE32(padded + 0) & 0x03FFFFFFu;
        h1 += (ReadLE32(padded + 3) >> 2) & 0x03FFFFFFu;
        h2 += (ReadLE32(padded + 6) >> 4) & 0x03FFFFFFu;
        h3 += (ReadLE32(padded + 9) >> 6) & 0x03FFFFFFu;
        h4 += (ReadLE32(padded + 12) >> 8) | (static_cast<std::uint32_t>(padded[16]) << 24);

        const std::uint64_t d0 = static_cast<std::uint64_t>(h0) * r0 + static_cast<std::uint64_t>(h1) * s4 +
                                 static_cast<std::uint64_t>(h2) * s3 + static_cast<std::uint64_t>(h3) * s2 +
                                 static_cast<std::uint64_t>(h4) * s1;
        const std::uint64_t d1 = static_cast<std::uint64_t>(h0) * r1 + static_cast<std::uint64_t>(h1) * r0 +
                                 static_cast<std::uint64_t>(h2) * s4 + static_cast<std::uint64_t>(h3) * s3 +
                                 static_cast<std::uint64_t>(h4) * s2;
        const std::uint64_t d2 = static_cast<std::uint64_t>(h0) * r2 + static_cast<std::uint64_t>(h1) * r1 +
                                 static_cast<std::uint64_t>(h2) * r0 + static_cast<std::uint64_t>(h3) * s4 +
                                 static_cast<std::uint64_t>(h4) * s3;
        const std::uint64_t d3 = static_cast<std::uint64_t>(h0) * r3 + static_cast<std::uint64_t>(h1) * r2 +
                                 static_cast<std::uint64_t>(h2) * r1 + static_cast<std::uint64_t>(h3) * r0 +
                                 static_cast<std::uint64_t>(h4) * s4;
        const std::uint64_t d4 = static_cast<std::uint64_t>(h0) * r4 + static_cast<std::uint64_t>(h1) * r3 +
                                 static_cast<std::uint64_t>(h2) * r2 + static_cast<std::uint64_t>(h3) * r1 +
                                 static_cast<std::uint64_t>(h4) * r0;

        std::uint64_t c = d0 >> 26; h0 = static_cast<std::uint32_t>(d0) & 0x03FFFFFFu;
        const std::uint64_t t1 = d1 + c; c = t1 >> 26; h1 = static_cast<std::uint32_t>(t1) & 0x03FFFFFFu;
        const std::uint64_t t2 = d2 + c; c = t2 >> 26; h2 = static_cast<std::uint32_t>(t2) & 0x03FFFFFFu;
        const std::uint64_t t3 = d3 + c; c = t3 >> 26; h3 = static_cast<std::uint32_t>(t3) & 0x03FFFFFFu;
        const std::uint64_t t4 = d4 + c; c = t4 >> 26; h4 = static_cast<std::uint32_t>(t4) & 0x03FFFFFFu;
        h0 += static_cast<std::uint32_t>(c) * 5u;
        c = h0 >> 26; h0 &= 0x03FFFFFFu;
        h1 += static_cast<std::uint32_t>(c);
    };

    auto feedRfcStream = [&](const std::uint8_t* ptr, std::size_t len) noexcept {
        std::size_t off = 0;
        while (off + 16u <= len) {
            feedBlock(ptr + off, 16u);
            off += 16u;
        }
        if (off < len) {
            std::uint8_t zeroPadded[16]{};
            std::memcpy(zeroPadded, ptr + off, len - off);
            feedBlock(zeroPadded, 16u);
        }
    };

    if (aadLen > 0) feedRfcStream(aad, aadLen);
    if (ctLen > 0) feedRfcStream(ct, ctLen);
    std::uint8_t lens[16]{};
    WriteLE64(lens + 0, static_cast<std::uint64_t>(aadLen));
    WriteLE64(lens + 8, static_cast<std::uint64_t>(ctLen));
    feedBlock(lens, 16u);

    std::uint32_t c = h1 >> 26; h1 &= 0x03FFFFFFu;
    h2 += c; c = h2 >> 26; h2 &= 0x03FFFFFFu;
    h3 += c; c = h3 >> 26; h3 &= 0x03FFFFFFu;
    h4 += c; c = h4 >> 26; h4 &= 0x03FFFFFFu;
    h0 += c * 5u; c = h0 >> 26; h0 &= 0x03FFFFFFu;
    h1 += c;

    std::uint32_t g0 = h0 + 5u; c = g0 >> 26; g0 &= 0x03FFFFFFu;
    std::uint32_t g1 = h1 + c;  c = g1 >> 26; g1 &= 0x03FFFFFFu;
    std::uint32_t g2 = h2 + c;  c = g2 >> 26; g2 &= 0x03FFFFFFu;
    std::uint32_t g3 = h3 + c;  c = g3 >> 26; g3 &= 0x03FFFFFFu;
    std::uint32_t g4 = h4 + c - (1u << 26);

    const std::uint32_t mask = (g4 >> 31) - 1u;
    g0 &= mask; g1 &= mask; g2 &= mask; g3 &= mask; g4 &= mask;
    const std::uint32_t nmask = ~mask;
    h0 = (h0 & nmask) | g0;
    h1 = (h1 & nmask) | g1;
    h2 = (h2 & nmask) | g2;
    h3 = (h3 & nmask) | g3;
    h4 = (h4 & nmask) | g4;

    const std::uint32_t f0 = (h0)       | (h1 << 26);
    const std::uint32_t f1 = (h1 >> 6)  | (h2 << 20);
    const std::uint32_t f2 = (h2 >> 12) | (h3 << 14);
    const std::uint32_t f3 = (h3 >> 18) | (h4 << 8);

    std::uint64_t acc = static_cast<std::uint64_t>(f0) + ReadLE32(otk + 16);
    WriteLE32(outTag + 0, static_cast<std::uint32_t>(acc));
    acc = static_cast<std::uint64_t>(f1) + ReadLE32(otk + 20) + (acc >> 32);
    WriteLE32(outTag + 4, static_cast<std::uint32_t>(acc));
    acc = static_cast<std::uint64_t>(f2) + ReadLE32(otk + 24) + (acc >> 32);
    WriteLE32(outTag + 8, static_cast<std::uint32_t>(acc));
    acc = static_cast<std::uint64_t>(f3) + ReadLE32(otk + 28) + (acc >> 32);
    WriteLE32(outTag + 12, static_cast<std::uint32_t>(acc));
}

bool ConstantTimeEqual16(const std::uint8_t a[16], const std::uint8_t b[16]) noexcept {
    std::uint8_t diff = 0;
    for (int i = 0; i < 16; ++i) diff |= static_cast<std::uint8_t>(a[i] ^ b[i]);
    return diff == 0;
}

std::uint64_t GenerateRandom64() noexcept {
    static std::mutex s_rngMutex;
    static std::uint64_t s_state = 0;
    static bool s_seeded = false;
    std::lock_guard<std::mutex> lock(s_rngMutex);
    if (!s_seeded) {
        std::uint64_t seed = static_cast<std::uint64_t>(
            std::chrono::high_resolution_clock::now().time_since_epoch().count()
        ) ^ reinterpret_cast<std::uintptr_t>(&s_state);
        try {
            std::random_device rd;
            seed ^= (static_cast<std::uint64_t>(rd()) << 32) ^ static_cast<std::uint64_t>(rd());
        } catch (...) {
        }
        s_state = (seed != 0u) ? seed : 0x9E3779B97F4A7C15ULL;
        s_seeded = true;
    }
    s_state += 0x9E3779B97F4A7C15ULL;
    std::uint64_t z = s_state;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

void EncodeWireHeaderAndCrc(std::uint8_t* dst, const WireHeader& h, const std::uint8_t* body, std::size_t bodySize) noexcept {
    WriteLE32(dst + 0, h.magic);
    dst[4] = static_cast<std::uint8_t>((h.version << 4) | (h.type & 0x0Fu));
    dst[5] = h.flags;
    WriteLE16(dst + 6, h.seq);
    WriteLE16(dst + 8, h.cumAck);
    dst[10] = h.fragIdx;
    dst[11] = h.fragCount;
    WriteLE64(dst + 12, h.sackBits);
    WriteLE32(dst + 20, h.fragMsgId);
    WriteLE16(dst + 24, static_cast<std::uint16_t>(bodySize));
    WriteLE16(dst + 26, h.reserved);
    WriteLE64(dst + 28, h.sessionToken);
    WriteLE32(dst + 36, 0u);
    if (body && bodySize > 0) {
        std::memcpy(dst + kWireHeaderSize, body, bodySize);
    }
    const std::uint32_t crc = ComputeCrc32(dst, kWireHeaderSize + bodySize);
    WriteLE32(dst + 36, crc);
}

bool DecodeAndValidateWireHeader(std::uint8_t* rxBuf, std::size_t rxLen, WireHeader& outHdr) noexcept {
    if (rxLen < kWireHeaderSize) return false;
    outHdr.magic = ReadLE32(rxBuf + 0);
    if (outHdr.magic != kProtoMagic) return false;

    const std::uint8_t verType = rxBuf[4];
    outHdr.version = static_cast<std::uint8_t>((verType >> 4) & 0x0Fu);
    outHdr.type = static_cast<std::uint8_t>(verType & 0x0Fu);
    if (outHdr.version != kProtoVersion) return false;
    if (outHdr.type < static_cast<std::uint8_t>(WireMsgType::ConnectReq) ||
        outHdr.type > static_cast<std::uint8_t>(WireMsgType::ConnectChallengeResp)) {
        return false;
    }

    outHdr.flags = rxBuf[5];
    outHdr.seq = ReadLE16(rxBuf + 6);
    outHdr.cumAck = ReadLE16(rxBuf + 8);
    outHdr.fragIdx = rxBuf[10];
    outHdr.fragCount = rxBuf[11];
    outHdr.sackBits = ReadLE64(rxBuf + 12);
    outHdr.fragMsgId = ReadLE32(rxBuf + 20);
    outHdr.payloadLen = ReadLE16(rxBuf + 24);
    outHdr.reserved = ReadLE16(rxBuf + 26);
    outHdr.sessionToken = ReadLE64(rxBuf + 28);
    outHdr.crc32 = ReadLE32(rxBuf + 36);

    if (outHdr.payloadLen > kMaxMtuFragmentPayload) return false;
    const std::size_t extraAead = ((outHdr.flags & kFlagEncrypted) != 0u) ? kAeadOverheadBytes : 0u;
    if (kWireHeaderSize + static_cast<std::size_t>(outHdr.payloadLen) + extraAead != rxLen) return false;

    // 校验头部与未加密时的整包 CRC32（加密时先验证 header CRC32，再验证 AEAD Poly1305 Tag）
    WriteLE32(rxBuf + 36, 0u);
    const std::size_t crcSpan = ((outHdr.flags & kFlagEncrypted) != 0u)
        ? kWireHeaderSize
        : (kWireHeaderSize + static_cast<std::size_t>(outHdr.payloadLen));
    const std::uint32_t actualCrc = ComputeCrc32(rxBuf, crcSpan);
    WriteLE32(rxBuf + 36, outHdr.crc32);
    return actualCrc == outHdr.crc32;
}

inline bool SeqNewer(std::uint16_t a, std::uint16_t b) noexcept {
    return (a != b) && (static_cast<std::uint16_t>(a - b) < 32768u);
}

#ifdef _WIN32
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidSock = INVALID_SOCKET;
void CloseNativeSocket(NativeSocket s) { if (s != INVALID_SOCKET) closesocket(s); }
void SetNonBlocking(NativeSocket s) { u_long mode = 1; ioctlsocket(s, FIONBIO, &mode); }
bool IsSocketWouldBlock(int err) noexcept { return err == WSAEWOULDBLOCK; }
bool IsSocketConnReset(int err) noexcept { return err == WSAECONNRESET; }
bool IsSocketMsgSize(int err) noexcept { return err == WSAEMSGSIZE; }
bool IsSocketInterrupted(int) noexcept { return false; }
int LastSocketError() noexcept { return WSAGetLastError(); }
#else
using NativeSocket = int;
constexpr NativeSocket kInvalidSock = -1;
void CloseNativeSocket(NativeSocket s) { if (s >= 0) close(s); }
void SetNonBlocking(NativeSocket s) {
    const int flags = fcntl(s, F_GETFL, 0);
    if (flags >= 0) fcntl(s, F_SETFL, flags | O_NONBLOCK);
}
bool IsSocketWouldBlock(int err) noexcept { return err == EWOULDBLOCK || err == EAGAIN; }
bool IsSocketConnReset(int err) noexcept { return err == ECONNRESET; }
bool IsSocketMsgSize(int err) noexcept { return err == EMSGSIZE; }
bool IsSocketInterrupted(int err) noexcept { return err == EINTR; }
int LastSocketError() noexcept { return errno; }
#endif

// 无堆分配对端地址键值（替代 MakeAddrKey 字符串拼接）
struct EndpointKey {
    std::uint8_t family = 0;
    std::uint16_t port = 0;
    std::uint8_t addr[16]{};

    static EndpointKey FromSockAddr(const sockaddr_storage& sa) noexcept {
        EndpointKey k{};
        if (sa.ss_family == AF_INET) {
            const auto* s4 = reinterpret_cast<const sockaddr_in*>(&sa);
            k.family = AF_INET;
            k.port = s4->sin_port;
            std::memcpy(k.addr, &s4->sin_addr, 4);
        } else if (sa.ss_family == AF_INET6) {
            const auto* s6 = reinterpret_cast<const sockaddr_in6*>(&sa);
            k.family = AF_INET6;
            k.port = s6->sin6_port;
            std::memcpy(k.addr, &s6->sin6_addr, 16);
        }
        return k;
    }

    bool operator==(const EndpointKey& o) const noexcept {
        return family == o.family && port == o.port && std::memcmp(addr, o.addr, 16) == 0;
    }
};

struct EndpointKeyHash {
    std::size_t operator()(const EndpointKey& k) const noexcept {
        std::uint64_t h = 14695981039346656037ULL;
        const auto mix = [&](std::uint8_t b) noexcept {
            h ^= static_cast<std::uint64_t>(b);
            h *= 1099511628211ULL;
        };
        mix(k.family);
        mix(static_cast<std::uint8_t>(k.port & 0xFFu));
        mix(static_cast<std::uint8_t>(k.port >> 8));
        const int len = (k.family == AF_INET6) ? 16 : 4;
        for (int i = 0; i < len; ++i) mix(k.addr[i]);
        return static_cast<std::size_t>(h);
    }
};

struct PendingReliableSlot {
    bool active = false;
    std::uint16_t seq = 0;
    std::uint8_t flags = 0;
    std::uint32_t fragMsgId = 0;
    std::uint8_t fragIdx = 0;
    std::uint8_t fragCount = 0;
    std::shared_ptr<const std::vector<std::uint8_t>> sharedPayload;
    std::size_t payloadOffset = 0;
    std::size_t payloadSize = 0;
    double sendTime = 0.0;
    double lastTxTime = 0.0;
    std::uint32_t retransmitCount = 0;
};

struct QueuedReliable {
    std::uint8_t flags = 0;
    std::uint32_t fragMsgId = 0;
    std::uint8_t fragIdx = 0;
    std::uint8_t fragCount = 0;
    std::shared_ptr<const std::vector<std::uint8_t>> sharedPayload;
    std::size_t payloadOffset = 0;
    std::size_t payloadSize = 0;
};

struct FragAssembly {
    std::uint8_t expectedCount = 0;
    std::uint8_t receivedCount = 0;
    std::uint64_t receivedMask = 0;
    std::size_t totalBytes = 0;
    std::vector<std::vector<std::uint8_t>> chunks;
    double createdTime = 0.0;
    double lastFragmentTime = 0.0;
    NetChannel channel = NetChannel::ReliableOrdered;
};

struct OutOfOrderPacket {
    WireHeader hdr{};
    std::vector<std::uint8_t> body;
};

struct PeerState {
    std::uint32_t peerId = 0;
    sockaddr_storage addr{};
    int addrLen = 0;
    EndpointKey addrKey{};
    bool handshakeComplete = false;
    std::uint64_t sessionToken = 0;
    std::uint64_t challengeCookie = 0;
    std::uint32_t remoteSenderSalt = 0;
    std::uint32_t txSenderSalt = 0;
    std::uint64_t txNonceCounter = 1;
    std::uint64_t maxRxNonce = 0;
    std::uint64_t replayBitmap = 0;

    std::uint16_t nextUnreliableTx = 1;
    std::uint16_t lastUnreliableRx = 0;
    bool hasUnreliableRx = false;

    // 64 槽位在途窗口（全 0..65535 模空间，无跳 0 断档）
    std::uint16_t nextReliableTx = 0;
    std::uint16_t oldestUnackedSeq = 0;
    std::size_t inFlightCount = 0;
    std::array<PendingReliableSlot, kReliableWindowSize> window{};
    std::deque<QueuedReliable> sendOverflow;

    // 接收侧：nextOrderedDeliver 为下一个待按序递交序号；cumAck = nextOrderedDeliver - 1
    std::uint16_t nextOrderedDeliver = 0;
    std::unordered_map<std::uint16_t, OutOfOrderPacket> outOfOrderReliable;
    std::unordered_map<std::uint32_t, FragAssembly> fragBuffer;
    std::uint32_t rxReliableSinceAck = 0;
    bool ackDirty = false;

    // Jacobson/Karels 自适应 SRTT/RTTVAR
    float srttSec = 0.02f;
    float rttvarSec = 0.01f;
    bool hasRttSample = false;
    float rttMs = 20.0f;

    double lastRxTime = 0.0;
    double lastHeartbeatTx = 0.0;
};

} // namespace

struct NetworkManager::Impl {
    NativeSocket sock = kInvalidSock;
    NetRole role = NetRole::Offline;
    std::uint16_t boundPort = 0;
    std::uint32_t maxClients = 100;
    std::uint32_t localClientId = 0;
    std::uint32_t nextClientId = 1;
    std::uint32_t nextFragMsgId = 1;
    double clockSec = 0.0;
    float peerTimeoutSec = 5.0f;

#ifdef _WIN32
    bool wsaStarted = false;
#endif

    std::unordered_map<std::uint32_t, PeerState> peers;
    std::unordered_map<EndpointKey, std::uint32_t, EndpointKeyHash> addrToPeer;
    std::deque<NetEvent> events;
    std::size_t overflowDropWarnCount = 0;
    std::array<std::uint8_t, kWireHeaderSize + kMaxMtuFragmentPayload + kAeadOverheadBytes> txScratch{};

    NetLimitsConfig limits{};
    bool hasPsk = false;
    std::array<std::uint8_t, 32> psk{};
    std::array<std::uint8_t, 32> challengeSecret{};
    std::uint32_t txSenderSalt = 0;
    std::uint64_t txNonceCounter = 1;
    std::uint32_t nextPeerSaltSeq = 1;
    NetFaultConfig faultCfg{};
    std::uint32_t faultRng = 1337u;
    NetStats stats{};

    struct IpRateEntry {
        double windowStart = 0.0;
        std::uint32_t count = 0;
    };
    struct DelayedDatagram {
        double deliverAt = 0.0;
        sockaddr_storage addr{};
        int addrLen = 0;
        std::vector<std::uint8_t> bytes;
    };
    std::unordered_map<EndpointKey, IpRateEntry, EndpointKeyHash> ipRateMap;
    std::vector<DelayedDatagram> delayedTxQueue;

    // 无状态时间分桶 Poly1305 Cookie：防御 SYN/ConnectReq 泛洪占满挑战表内存
    std::uint64_t ComputeStatelessCookie(const EndpointKey& k, std::uint64_t timeBucket) const noexcept {
        std::uint8_t nonce12[12]{};
        WriteLE32(nonce12 + 0, static_cast<std::uint32_t>(timeBucket & 0xFFFFFFFFULL));
        WriteLE64(nonce12 + 4, (timeBucket >> 32) ^ 0x56544E54434F4F4BULL);
        std::uint8_t otk[64]{};
        ChaCha20Block(challengeSecret.data(), 0u, nonce12, otk);

        std::uint8_t msg[27]{};
        msg[0] = k.family;
        WriteLE16(msg + 1, k.port);
        std::memcpy(msg + 3, k.addr, 16);
        WriteLE64(msg + 19, timeBucket);

        std::uint8_t tag[16]{};
        Poly1305Mac(otk, nullptr, 0, msg, sizeof(msg), tag);
        const std::uint64_t cookie = ReadLE64(tag) ^ ReadLE64(tag + 8);
        return (cookie != 0u) ? cookie : 1u;
    }

    std::uint32_t AllocatePeerServerSalt() noexcept {
        const std::uint32_t rnd = static_cast<std::uint32_t>(GenerateRandom64() & 0x0000FFFFULL);
        const std::uint32_t seq = (nextPeerSaltSeq++ & 0x00007FFFu) | 0x00000001u;
        return 0x80000000u | (rnd << 15) | seq;
    }

    float NextFaultFloat01() noexcept {
        faultRng ^= (faultRng << 13);
        faultRng ^= (faultRng >> 17);
        faultRng ^= (faultRng << 5);
        return static_cast<float>(faultRng & 0x00FFFFFFu) / static_cast<float>(0x01000000u);
    }

    bool CheckIpRateLimit(const sockaddr_storage& sa) noexcept {
        if (limits.maxConnectsPerIpPerSec == 0u) {
            ++stats.droppedRateLimit;
            return false;
        }
        EndpointKey ipOnly = EndpointKey::FromSockAddr(sa);
        ipOnly.port = 0;
        auto existing = ipRateMap.find(ipOnly);
        if (existing == ipRateMap.end() && ipRateMap.size() >= 4096u) {
            auto oldest = ipRateMap.begin();
            for (auto it = ipRateMap.begin(); it != ipRateMap.end(); ++it) {
                if (it->second.windowStart < oldest->second.windowStart) oldest = it;
            }
            ipRateMap.erase(oldest);
        }
        auto& entry = ipRateMap[ipOnly];
        if (clockSec - entry.windowStart >= 1.0) {
            entry.windowStart = clockSec;
            entry.count = 1u;
            return true;
        }
        if (entry.count >= limits.maxConnectsPerIpPerSec) {
            ++stats.droppedRateLimit;
            return false;
        }
        ++entry.count;
        return true;
    }

    void FlushDelayedTx() {
        if (delayedTxQueue.empty() || sock == kInvalidSock) return;
        for (std::size_t i = 0; i < delayedTxQueue.size();) {
            if (clockSec >= delayedTxQueue[i].deliverAt) {
                sendto(sock, reinterpret_cast<const char*>(delayedTxQueue[i].bytes.data()),
                       static_cast<int>(delayedTxQueue[i].bytes.size()), 0,
                       reinterpret_cast<const sockaddr*>(&delayedTxQueue[i].addr), delayedTxQueue[i].addrLen);
                ++stats.txPackets;
                delayedTxQueue[i] = std::move(delayedTxQueue.back());
                delayedTxQueue.pop_back();
            } else {
                ++i;
            }
        }
    }

    bool EnsureSocket(std::uint16_t port) {
#ifdef _WIN32
        if (!wsaStarted) {
            WSADATA wsa{};
            if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
            wsaStarted = true;
        }
#endif
        sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (sock == kInvalidSock) return false;
        SetNonBlocking(sock);

        sockaddr_in sin{};
        sin.sin_family = AF_INET;
        sin.sin_addr.s_addr = INADDR_ANY;
        sin.sin_port = htons(port);
        if (bind(sock, reinterpret_cast<const sockaddr*>(&sin), sizeof(sin)) != 0) {
            CloseNativeSocket(sock);
            sock = kInvalidSock;
            return false;
        }

        sockaddr_in actual{};
#ifdef _WIN32
        int len = sizeof(actual);
#else
        socklen_t len = sizeof(actual);
#endif
        if (getsockname(sock, reinterpret_cast<sockaddr*>(&actual), &len) == 0) {
            boundPort = ntohs(actual.sin_port);
        }
        return true;
    }

    void PushEvent(NetEvent ev) {
        if (events.size() >= kMaxQueuedEvents) {
            // 有界队列：优先丢弃最旧的 Packet 事件，避免连接/断开通知丢失
            bool dropped = false;
            for (auto it = events.begin(); it != events.end(); ++it) {
                if (it->type == NetEventType::Packet) {
                    events.erase(it);
                    dropped = true;
                    break;
                }
            }
            if (!dropped) events.pop_front();
            if (++overflowDropWarnCount == 1u || (overflowDropWarnCount % 128u) == 0u) {
                VIPTERRA_LOG_WARN("Net", "Event queue full (", kMaxQueuedEvents, "), dropped oldest event (total=", overflowDropWarnCount, ")");
            }
        }
        events.push_back(std::move(ev));
    }

    void SendRaw(const sockaddr_storage& addr, int addrLen, const std::uint8_t* data, std::size_t size) {
        if (sock == kInvalidSock || !data || size == 0) return;
        if (faultCfg.enabled) {
            if (faultCfg.dropRate > 0.0f && NextFaultFloat01() < faultCfg.dropRate) {
                return;
            }
            const bool doCorrupt = (faultCfg.corruptRate > 0.0f && NextFaultFloat01() < faultCfg.corruptRate);
            const bool doDup = (faultCfg.duplicateRate > 0.0f && NextFaultFloat01() < faultCfg.duplicateRate);
            const bool doReorder = (faultCfg.reorderRate > 0.0f && NextFaultFloat01() < faultCfg.reorderRate);
            if (doCorrupt || doDup || doReorder || faultCfg.delayMs > 0.0f) {
                std::vector<std::uint8_t> pkt(data, data + size);
                if (doCorrupt && !pkt.empty()) {
                    pkt[pkt.size() - 1u] ^= 0x5Au;
                }
                const double extraDelay = (faultCfg.delayMs * 0.001) + (doReorder ? 0.015 : 0.0);
                if (extraDelay > 0.0) {
                    delayedTxQueue.push_back({clockSec + extraDelay, addr, addrLen, pkt});
                    if (doDup) {
                        delayedTxQueue.push_back({clockSec + extraDelay + 0.002, addr, addrLen, pkt});
                    }
                    return;
                }
                sendto(sock, reinterpret_cast<const char*>(pkt.data()), static_cast<int>(pkt.size()), 0,
                       reinterpret_cast<const sockaddr*>(&addr), addrLen);
                ++stats.txPackets;
                if (doDup) {
                    sendto(sock, reinterpret_cast<const char*>(pkt.data()), static_cast<int>(pkt.size()), 0,
                           reinterpret_cast<const sockaddr*>(&addr), addrLen);
                    ++stats.txPackets;
                }
                return;
            }
        }
        const int sent = sendto(sock, reinterpret_cast<const char*>(data), static_cast<int>(size), 0,
                                reinterpret_cast<const sockaddr*>(&addr), addrLen);
        if (sent < 0) {
            const int err = LastSocketError();
            if (!IsSocketWouldBlock(err)) {
                VIPTERRA_LOG_WARN("Net", "sendto failed (err=", err, ", bytes=", size, ")");
            }
        } else {
            ++stats.txPackets;
        }
    }

    void EncodeAndSendPacket(const sockaddr_storage& addr, int addrLen, WireHeader hdr,
                             const std::uint8_t* body, std::size_t bodySize,
                             std::uint32_t senderSalt, std::uint64_t& nonceCounter) {
        if (hasPsk) {
            hdr.flags = static_cast<std::uint8_t>(hdr.flags | kFlagEncrypted);
            EncodeWireHeaderAndCrc(txScratch.data(), hdr, nullptr, 0);
            WriteLE16(txScratch.data() + 24, static_cast<std::uint16_t>(bodySize));
            WriteLE32(txScratch.data() + 36, 0u);
            const std::uint32_t hdrCrc = ComputeCrc32(txScratch.data(), kWireHeaderSize);
            WriteLE32(txScratch.data() + 36, hdrCrc);

            const std::uint64_t pktNonce = nonceCounter++;
            std::uint8_t nonce12[12]{};
            WriteLE32(nonce12 + 0, senderSalt);
            WriteLE64(nonce12 + 4, pktNonce);

            std::uint8_t otkBlock[64]{};
            ChaCha20Block(psk.data(), 0u, nonce12, otkBlock);

            std::uint8_t* outSaltPtr = txScratch.data() + kWireHeaderSize;
            WriteLE32(outSaltPtr + 0, senderSalt);
            WriteLE64(outSaltPtr + 4, pktNonce);
            std::uint8_t* ctPtr = outSaltPtr + 12u;
            if (body && bodySize > 0) {
                ChaCha20Xor(psk.data(), 1u, nonce12, body, ctPtr, bodySize);
            }
            std::uint8_t* tagPtr = ctPtr + bodySize;
            Poly1305Mac(otkBlock, txScratch.data(), 36u, ctPtr, bodySize, tagPtr);
            SendRaw(addr, addrLen, txScratch.data(), kWireHeaderSize + bodySize + kAeadOverheadBytes);
        } else {
            EncodeWireHeaderAndCrc(txScratch.data(), hdr, body, bodySize);
            SendRaw(addr, addrLen, txScratch.data(), kWireHeaderSize + bodySize);
        }
    }

    bool TryDecryptAndVerifyPacket(
        std::uint8_t* rxBuf,
        const WireHeader& hdr,
        std::uint32_t& outSenderSalt,
        std::uint64_t& outPktNonce
    ) noexcept {
        outSenderSalt = 0u;
        outPktNonce = 0u;
        if (!hasPsk) {
            return (hdr.flags & kFlagEncrypted) == 0u;
        }
        if ((hdr.flags & kFlagEncrypted) == 0u) {
            ++stats.droppedAuthPackets;
            return false;
        }
        const std::uint8_t* hdrExtPtr = rxBuf + kWireHeaderSize;
        const std::uint32_t senderSalt = ReadLE32(hdrExtPtr + 0);
        const std::uint64_t pktNonce = ReadLE64(hdrExtPtr + 4);
        const bool expectServerMsb = (role != NetRole::Server);
        const bool actualServerMsb = (senderSalt & 0x80000000u) != 0u;
        if (pktNonce == 0u || (senderSalt & 0x7FFFFFFFu) == 0u || actualServerMsb != expectServerMsb) {
            ++stats.droppedAuthPackets;
            return false;
        }
        std::uint8_t nonce12[12]{};
        WriteLE32(nonce12 + 0, senderSalt);
        WriteLE64(nonce12 + 4, pktNonce);

        std::uint8_t otkBlock[64]{};
        ChaCha20Block(psk.data(), 0u, nonce12, otkBlock);

        std::uint8_t* ctPtr = rxBuf + kWireHeaderSize + 12u;
        const std::size_t bodySz = static_cast<std::size_t>(hdr.payloadLen);
        const std::uint8_t* rxTag = ctPtr + bodySz;
        std::uint8_t expectedTag[16]{};
        Poly1305Mac(otkBlock, rxBuf, 36u, ctPtr, bodySz, expectedTag);
        if (!ConstantTimeEqual16(expectedTag, rxTag)) {
            ++stats.droppedAuthPackets;
            return false;
        }
        if (bodySz > 0) {
            ChaCha20Xor(psk.data(), 1u, nonce12, ctPtr, ctPtr, bodySz);
            std::memmove(rxBuf + kWireHeaderSize, ctPtr, bodySz);
        }
        outSenderSalt = senderSalt;
        outPktNonce = pktNonce;
        return true;
    }

    bool CheckAndAdvanceReplayWindow(PeerState& peer, std::uint64_t pktNonce) noexcept {
        if (!hasPsk) return true;
        if (pktNonce == 0u) {
            ++stats.droppedReplay;
            return false;
        }
        if (pktNonce > peer.maxRxNonce) {
            const std::uint64_t shift = pktNonce - peer.maxRxNonce;
            peer.replayBitmap = (shift >= 64u) ? 1ULL : ((peer.replayBitmap << shift) | 1ULL);
            peer.maxRxNonce = pktNonce;
            return true;
        }
        const std::uint64_t diff = peer.maxRxNonce - pktNonce;
        if (diff >= 64u || (peer.replayBitmap & (1ULL << diff)) != 0ULL) {
            ++stats.droppedReplay;
            return false;
        }
        peer.replayBitmap |= (1ULL << diff);
        return true;
    }

    static std::uint16_t ComputePeerCumAck(const PeerState& peer) noexcept {
        return static_cast<std::uint16_t>(peer.nextOrderedDeliver - 1u);
    }

    static std::uint64_t ComputePeerSackBits(const PeerState& peer) noexcept {
        std::uint64_t bits = 0;
        for (const auto& kv : peer.outOfOrderReliable) {
            const std::uint16_t off = static_cast<std::uint16_t>(kv.first - peer.nextOrderedDeliver);
            if (off < kReliableWindowSize) {
                bits |= (1ULL << off);
            }
        }
        return bits;
    }

    void SendControlPacket(PeerState& peer, WireMsgType type, std::uint32_t fragMsgId = 0, std::uint64_t overrideToken = 0) {
        WireHeader hdr{};
        hdr.magic = kProtoMagic;
        hdr.version = kProtoVersion;
        hdr.type = static_cast<std::uint8_t>(type);
        hdr.flags = peer.handshakeComplete ? kFlagHasAck : 0u;
        hdr.cumAck = ComputePeerCumAck(peer);
        hdr.sackBits = ComputePeerSackBits(peer);
        hdr.fragMsgId = fragMsgId;
        hdr.sessionToken = (overrideToken != 0u) ? overrideToken : peer.sessionToken;
        EncodeAndSendPacket(peer.addr, peer.addrLen, hdr, nullptr, 0, peer.txSenderSalt, peer.txNonceCounter);
        if (peer.handshakeComplete) {
            peer.ackDirty = false;
            peer.rxReliableSinceAck = 0;
        }
    }

    void TransmitReliableSlot(PeerState& peer, const PendingReliableSlot& slot) {
        WireHeader hdr{};
        hdr.magic = kProtoMagic;
        hdr.version = kProtoVersion;
        hdr.type = static_cast<std::uint8_t>(WireMsgType::Reliable);
        hdr.flags = static_cast<std::uint8_t>(slot.flags | kFlagHasAck);
        hdr.seq = slot.seq;
        hdr.cumAck = ComputePeerCumAck(peer);
        hdr.fragIdx = slot.fragIdx;
        hdr.fragCount = slot.fragCount;
        hdr.sackBits = ComputePeerSackBits(peer);
        hdr.fragMsgId = slot.fragMsgId;
        hdr.sessionToken = peer.sessionToken;
        const std::uint8_t* bodyPtr = (slot.sharedPayload && slot.payloadSize > 0)
            ? (slot.sharedPayload->data() + slot.payloadOffset)
            : nullptr;
        EncodeAndSendPacket(peer.addr, peer.addrLen, hdr, bodyPtr, slot.payloadSize, peer.txSenderSalt, peer.txNonceCounter);
        peer.ackDirty = false;
        peer.rxReliableSinceAck = 0;
    }

    void PumpOverflowQueue(PeerState& peer) {
        if (!peer.handshakeComplete) return;
        while (peer.inFlightCount < kReliableWindowSize &&
               static_cast<std::uint16_t>(peer.nextReliableTx - peer.oldestUnackedSeq) < kReliableWindowSize &&
               !peer.sendOverflow.empty()) {
            QueuedReliable q = std::move(peer.sendOverflow.front());
            peer.sendOverflow.pop_front();

            const std::uint16_t seq = peer.nextReliableTx++;
            PendingReliableSlot& slot = peer.window[seq & (kReliableWindowSize - 1u)];
            slot.active = true;
            slot.seq = seq;
            slot.flags = q.flags;
            slot.fragMsgId = q.fragMsgId;
            slot.fragIdx = q.fragIdx;
            slot.fragCount = q.fragCount;
            slot.sharedPayload = std::move(q.sharedPayload);
            slot.payloadOffset = q.payloadOffset;
            slot.payloadSize = q.payloadSize;
            slot.sendTime = clockSec;
            slot.lastTxTime = clockSec;
            slot.retransmitCount = 0;
            ++peer.inFlightCount;

            TransmitReliableSlot(peer, slot);
        }
    }

    void UpdatePeerRtt(PeerState& peer, float sampleSec) noexcept {
        sampleSec = std::clamp(sampleSec, 0.0002f, 5.0f);
        if (!peer.hasRttSample) {
            peer.srttSec = sampleSec;
            peer.rttvarSec = sampleSec * 0.5f;
            peer.hasRttSample = true;
        } else {
            const float diff = std::fabs(peer.srttSec - sampleSec);
            peer.rttvarSec = 0.75f * peer.rttvarSec + 0.25f * diff;
            peer.srttSec = 0.875f * peer.srttSec + 0.125f * sampleSec;
        }
        peer.rttMs = peer.srttSec * 1000.0f;
    }

    void ProcessRemoteAcks(PeerState& peer, std::uint16_t cumAck, std::uint64_t sackBits) {
        if (peer.inFlightCount == 0) return;

        // 校验 cumAck 是否落在合法回绕窗口内（防畸形或乱序旧 cumAck 误确认未来/Wrap 槽位）
        const std::uint16_t oldestPlus1 = static_cast<std::uint16_t>(peer.oldestUnackedSeq + 1u);
        const std::uint16_t cumAdvance = static_cast<std::uint16_t>(static_cast<std::uint16_t>(cumAck + 1u) - peer.oldestUnackedSeq);
        const bool cumInFlight = (cumAdvance >= 1u && cumAdvance <= kReliableWindowSize &&
                                  !SeqNewer(static_cast<std::uint16_t>(cumAck + 1u), peer.nextReliableTx));
        const bool cumAtExpectedBase = (cumAck == static_cast<std::uint16_t>(peer.oldestUnackedSeq - 1u));
        if (!cumInFlight && !cumAtExpectedBase && SeqNewer(static_cast<std::uint16_t>(oldestPlus1 - 1u), cumAck)) {
            const std::uint16_t behind = static_cast<std::uint16_t>(peer.oldestUnackedSeq - (cumAck + 1u));
            if (behind > kReliableWindowSize) return;
        }

        for (std::size_t i = 0; i < kReliableWindowSize; ++i) {
            PendingReliableSlot& slot = peer.window[i];
            if (!slot.active) continue;

            bool acked = false;
            if (cumInFlight && !SeqNewer(slot.seq, cumAck)) {
                acked = true;
            } else {
                const std::uint16_t diff = static_cast<std::uint16_t>(slot.seq - cumAck);
                if (diff >= 1u && diff <= kReliableWindowSize && (sackBits & (1ULL << (diff - 1u))) != 0ULL) {
                    acked = true;
                }
            }

            if (acked) {
                // Karn 算法：仅对未发生重传的原始数据包采样 RTT
                if (slot.retransmitCount == 0) {
                    UpdatePeerRtt(peer, static_cast<float>(clockSec - slot.sendTime));
                }
                slot.active = false;
                slot.sharedPayload.reset();
                --peer.inFlightCount;
            }
        }

        while (peer.inFlightCount > 0 && !peer.window[peer.oldestUnackedSeq & (kReliableWindowSize - 1u)].active) {
            ++peer.oldestUnackedSeq;
        }
        if (peer.inFlightCount == 0) {
            peer.oldestUnackedSeq = peer.nextReliableTx;
        }

        PumpOverflowQueue(peer);
    }

    bool QueuePacketToPeer(
        PeerState& peer,
        NetChannel channel,
        const std::shared_ptr<const std::vector<std::uint8_t>>& sharedPayload
    ) {
        const std::size_t size = sharedPayload ? sharedPayload->size() : 0u;
        if (size > limits.maxReassembledBytes || size > kMaxReassembledBytes) {
            ++stats.droppedBackpressure;
            return false;
        }

        if (channel == NetChannel::UnreliableSequenced) {
            const std::size_t maxSingle = std::min(kMaxMtuFragmentPayload, limits.maxPacketBytes);
            if (size > maxSingle) {
                ++stats.droppedBackpressure;
                return false;
            }
            WireHeader hdr{};
            hdr.magic = kProtoMagic;
            hdr.version = kProtoVersion;
            hdr.type = static_cast<std::uint8_t>(WireMsgType::Unreliable);
            hdr.flags = peer.handshakeComplete ? kFlagHasAck : 0u;
            hdr.seq = peer.nextUnreliableTx++;
            hdr.cumAck = ComputePeerCumAck(peer);
            hdr.sackBits = ComputePeerSackBits(peer);
            hdr.sessionToken = peer.sessionToken;
            const std::uint8_t* bodyPtr = (size > 0) ? sharedPayload->data() : nullptr;
            EncodeAndSendPacket(peer.addr, peer.addrLen, hdr, bodyPtr, size, peer.txSenderSalt, peer.txNonceCounter);
            return true;
        }

        // ReliableOrdered：支持超大包自动分片（受背压队列上限保护）
        const std::size_t mtuFrag = std::max<std::size_t>(128u, std::min(kMaxMtuFragmentPayload, limits.maxPacketBytes));
        const std::size_t fragCountSz = std::max<std::size_t>(1u, (size + mtuFrag - 1u) / mtuFrag);
        if (fragCountSz > kMaxFragmentsPerMsg ||
            (peer.inFlightCount + peer.sendOverflow.size() + fragCountSz) > limits.maxPendingReliable ||
            (peer.sendOverflow.size() + fragCountSz) > limits.maxSendOverflow) {
            ++stats.droppedBackpressure;
            return false;
        }
        const std::uint8_t fragCount = static_cast<std::uint8_t>(fragCountSz);
        const std::uint32_t msgId = (fragCount > 1u) ? nextFragMsgId++ : 0u;
        const std::uint8_t flags = (fragCount > 1u) ? kFlagFragmented : 0u;

        for (std::uint8_t fi = 0; fi < fragCount; ++fi) {
            const std::size_t off = static_cast<std::size_t>(fi) * mtuFrag;
            const std::size_t chunkSz = std::min(mtuFrag, size - off);
            peer.sendOverflow.push_back(QueuedReliable{
                flags, msgId, fi, fragCount, sharedPayload, off, chunkSz
            });
        }
        PumpOverflowQueue(peer);
        return true;
    }

    void DeliverPayload(PeerState& peer, NetChannel ch, const WireHeader& hdr, const std::uint8_t* body, std::size_t bodySz) {
        if ((hdr.flags & kFlagFragmented) == 0u || hdr.fragCount <= 1u) {
            PushEvent({NetEventType::Packet, peer.peerId, ch, std::vector<std::uint8_t>(body, body + bodySz)});
            return;
        }

        if (hdr.fragCount > kMaxFragmentsPerMsg || hdr.fragIdx >= hdr.fragCount) {
            return;
        }

        auto it = peer.fragBuffer.find(hdr.fragMsgId);
        if (it == peer.fragBuffer.end()) {
            if (peer.fragBuffer.size() >= kMaxPendingFragMsgsPerPeer) {
                // 驱逐最老的未完成分片重组槽，防止恶意/丢包占满内存
                auto oldestIt = peer.fragBuffer.begin();
                for (auto jt = peer.fragBuffer.begin(); jt != peer.fragBuffer.end(); ++jt) {
                    if (jt->second.createdTime < oldestIt->second.createdTime) oldestIt = jt;
                }
                peer.fragBuffer.erase(oldestIt);
            }
            auto [insIt, ok] = peer.fragBuffer.emplace(hdr.fragMsgId, FragAssembly{});
            it = insIt;
            it->second.expectedCount = hdr.fragCount;
            it->second.chunks.resize(hdr.fragCount);
            it->second.createdTime = clockSec;
            it->second.lastFragmentTime = clockSec;
            it->second.channel = ch;
        }

        FragAssembly& asmState = it->second;
        if (asmState.expectedCount != hdr.fragCount) {
            return;
        }
        asmState.lastFragmentTime = clockSec;

        const std::size_t maxAsmBytes = std::min(kMaxReassembledBytes, limits.maxReassembledBytes);
        const std::uint64_t bit = 1ULL << hdr.fragIdx;
        if ((asmState.receivedMask & bit) == 0ULL) {
            if (asmState.totalBytes + bodySz > maxAsmBytes) {
                peer.fragBuffer.erase(it);
                return;
            }
            asmState.chunks[hdr.fragIdx].assign(body, body + bodySz);
            asmState.receivedMask |= bit;
            asmState.totalBytes += bodySz;
            ++asmState.receivedCount;
        }

        if (asmState.receivedCount == asmState.expectedCount) {
            std::vector<std::uint8_t> merged;
            merged.reserve(asmState.totalBytes);
            for (const auto& c : asmState.chunks) {
                merged.insert(merged.end(), c.begin(), c.end());
            }
            peer.fragBuffer.erase(it);
            PushEvent({NetEventType::Packet, peer.peerId, ch, std::move(merged)});
        }
    }

    void HandleReliablePayload(PeerState& peer, const WireHeader& hdr, const std::uint8_t* body, std::size_t bodySz) {
        if ((hdr.flags & kFlagFragmented) != 0u) {
            if (hdr.fragCount < 2u || hdr.fragCount > kMaxFragmentsPerMsg || hdr.fragIdx >= hdr.fragCount) {
                return;
            }
        }

        peer.ackDirty = true;
        ++peer.rxReliableSinceAck;

        if (hdr.seq == peer.nextOrderedDeliver) {
            DeliverPayload(peer, NetChannel::ReliableOrdered, hdr, body, bodySz);
            ++peer.nextOrderedDeliver;
            while (true) {
                auto oit = peer.outOfOrderReliable.find(peer.nextOrderedDeliver);
                if (oit == peer.outOfOrderReliable.end()) break;
                const WireHeader oh = oit->second.hdr;
                const auto& ob = oit->second.body;
                DeliverPayload(peer, NetChannel::ReliableOrdered, oh, ob.data(), ob.size());
                peer.outOfOrderReliable.erase(oit);
                ++peer.nextOrderedDeliver;
            }
        } else if (SeqNewer(hdr.seq, peer.nextOrderedDeliver)) {
            const std::uint16_t dist = static_cast<std::uint16_t>(hdr.seq - peer.nextOrderedDeliver);
            if (dist < kReliableWindowSize) {
                OutOfOrderPacket pkt;
                pkt.hdr = hdr;
                pkt.body.assign(body, body + bodySz);
                peer.outOfOrderReliable.try_emplace(hdr.seq, std::move(pkt));
            }
        }

        if (peer.rxReliableSinceAck >= 16u) {
            SendControlPacket(peer, WireMsgType::AckOnly);
        }
    }
};

NetworkManager::NetworkManager() : m_impl(std::make_unique<Impl>()) {}
NetworkManager::~NetworkManager() { Disconnect(); }

bool NetworkManager::StartServer(std::uint16_t port, std::uint32_t maxClients) {
    Disconnect();
    m_impl->maxClients = std::max(1u, maxClients);
    if (!m_impl->EnsureSocket(port)) {
        VIPTERRA_LOG_ERROR("Net", "Failed to start UDP server on port: ", port);
        return false;
    }
    m_impl->role = NetRole::Server;
    m_impl->nextClientId = 1;
    std::uint32_t salt = static_cast<std::uint32_t>(GenerateRandom64() & 0x7FFFFFFFULL);
    if (salt == 0u) salt = 1u;
    m_impl->txSenderSalt = salt | 0x80000000u; // 最高位 1 标识 Server 发送方
    m_impl->txNonceCounter = 1u;
    m_impl->nextPeerSaltSeq = 1u;
    for (int i = 0; i < 4; ++i) {
        WriteLE64(m_impl->challengeSecret.data() + i * 8, GenerateRandom64());
    }
    VIPTERRA_LOG_INFO("Net", "UDP server started (Port=", m_impl->boundPort, ", MaxClients=", m_impl->maxClients, ")");
    return true;
}

bool NetworkManager::Connect(const std::string& host, std::uint16_t port) {
    Disconnect();
    if (!m_impl->EnsureSocket(0)) {
        VIPTERRA_LOG_ERROR("Net", "Failed to initialize client UDP socket");
        return false;
    }

    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(port);
    if (inet_pton(AF_INET, host.c_str(), &dst.sin_addr) != 1) {
        addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        addrinfo* res = nullptr;
        if (getaddrinfo(host.c_str(), nullptr, &hints, &res) == 0 && res) {
            std::memcpy(&dst, res->ai_addr, sizeof(sockaddr_in));
            dst.sin_port = htons(port);
            freeaddrinfo(res);
        } else {
            Disconnect();
            return false;
        }
    }

    PeerState serverPeer;
    serverPeer.peerId = 0;
    std::memcpy(&serverPeer.addr, &dst, sizeof(dst));
    serverPeer.addrLen = sizeof(dst);
    serverPeer.addrKey = EndpointKey::FromSockAddr(serverPeer.addr);
    serverPeer.lastRxTime = m_impl->clockSec;

    m_impl->role = NetRole::Client;
    m_impl->localClientId = 0;
    std::uint32_t salt = static_cast<std::uint32_t>(GenerateRandom64() & 0x7FFFFFFFULL);
    if (salt == 0u) salt = 1u;
    serverPeer.txSenderSalt = salt; // 最高位 0 标识 Client 发送方（每会话随机独立）
    serverPeer.txNonceCounter = 1u;
    m_impl->txSenderSalt = salt;
    m_impl->txNonceCounter = 1u;
    m_impl->addrToPeer[serverPeer.addrKey] = 0;
    m_impl->peers.emplace(0, std::move(serverPeer));

    m_impl->SendControlPacket(m_impl->peers[0], WireMsgType::ConnectReq);
    return true;
}

void NetworkManager::Disconnect() {
    if (m_impl->sock != kInvalidSock) {
        for (auto& kv : m_impl->peers) {
            m_impl->SendControlPacket(kv.second, WireMsgType::Disconnect);
        }
        CloseNativeSocket(m_impl->sock);
        m_impl->sock = kInvalidSock;
    }
    m_impl->peers.clear();
    m_impl->addrToPeer.clear();
    m_impl->ipRateMap.clear();
    m_impl->delayedTxQueue.clear();
    m_impl->events.clear();
    m_impl->role = NetRole::Offline;
    m_impl->boundPort = 0;
    m_impl->localClientId = 0;
#ifdef _WIN32
    if (m_impl->wsaStarted) {
        WSACleanup();
        m_impl->wsaStarted = false;
    }
#endif
}

void NetworkManager::Poll(float deltaTime) {
    if (m_impl->role == NetRole::Offline || m_impl->sock == kInvalidSock) return;
    m_impl->clockSec += std::max(0.0f, deltaTime);
    m_impl->FlushDelayedTx();

    std::uint8_t rxBuf[2048]{};
    for (int iter = 0; iter < 512; ++iter) {
        sockaddr_storage from{};
#ifdef _WIN32
        int fromLen = sizeof(from);
#else
        socklen_t fromLen = sizeof(from);
#endif
        const int n = recvfrom(m_impl->sock, reinterpret_cast<char*>(rxBuf), sizeof(rxBuf), 0,
                               reinterpret_cast<sockaddr*>(&from), &fromLen);
        if (n < 0) {
            const int err = LastSocketError();
            if (IsSocketConnReset(err) || IsSocketInterrupted(err)) continue; // Windows UDP 对端不可达 ICMP 或 POSIX EINTR
            if (IsSocketMsgSize(err)) {
                ++m_impl->stats.droppedMalformed;
                continue;
            }
            break;
        }
        if (n < static_cast<int>(kWireHeaderSize)) {
            ++m_impl->stats.droppedMalformed;
            continue; // 畸形短包不能中断后续正常队列读取
        }

        WireHeader hdr{};
        if (!DecodeAndValidateWireHeader(rxBuf, static_cast<std::size_t>(n), hdr)) {
            ++m_impl->stats.droppedMalformed;
            continue;
        }
        std::uint32_t pktSenderSalt = 0;
        std::uint64_t pktNonce = 0;
        if (!m_impl->TryDecryptAndVerifyPacket(rxBuf, hdr, pktSenderSalt, pktNonce)) {
            continue;
        }
        ++m_impl->stats.rxPackets;

        const EndpointKey key = EndpointKey::FromSockAddr(from);
        const WireMsgType msgType = static_cast<WireMsgType>(hdr.type);
        const std::uint8_t* body = rxBuf + kWireHeaderSize;
        const std::size_t bodySz = static_cast<std::size_t>(hdr.payloadLen);

        if (msgType == WireMsgType::Unreliable && (hdr.flags & kFlagFragmented) != 0u) {
            ++m_impl->stats.droppedMalformed;
            continue;
        }

        if (m_impl->role == NetRole::Server && msgType == WireMsgType::ConnectReq) {
            if (!m_impl->CheckIpRateLimit(from)) continue;
            auto keyIt = m_impl->addrToPeer.find(key);
            if (keyIt != m_impl->addrToPeer.end()) {
                auto& p = m_impl->peers[keyIt->second];
                if (m_impl->hasPsk && p.remoteSenderSalt != 0u && pktSenderSalt != p.remoteSenderSalt) {
                    ++m_impl->stats.droppedAuthPackets;
                    continue;
                }
                if (!m_impl->CheckAndAdvanceReplayWindow(p, pktNonce)) {
                    continue;
                }
                p.lastRxTime = m_impl->clockSec;
                m_impl->SendControlPacket(p, WireMsgType::ConnectAccept, p.peerId);
            } else {
                const std::uint64_t bucket = static_cast<std::uint64_t>(std::max(0.0, m_impl->clockSec) / 5.0);
                WireHeader chHdr{};
                chHdr.magic = kProtoMagic;
                chHdr.version = kProtoVersion;
                chHdr.type = static_cast<std::uint8_t>(WireMsgType::ConnectChallenge);
                chHdr.sessionToken = m_impl->ComputeStatelessCookie(key, bucket);
                m_impl->EncodeAndSendPacket(from, fromLen, chHdr, nullptr, 0,
                                            m_impl->txSenderSalt, m_impl->txNonceCounter);
            }
            continue;
        }

        if (m_impl->role == NetRole::Server && msgType == WireMsgType::ConnectChallengeResp) {
            if (!m_impl->CheckIpRateLimit(from)) continue;
            const std::uint64_t bucket = static_cast<std::uint64_t>(std::max(0.0, m_impl->clockSec) / 5.0);
            const std::uint64_t cNow = m_impl->ComputeStatelessCookie(key, bucket);
            const std::uint64_t cPrev = (bucket > 0u) ? m_impl->ComputeStatelessCookie(key, bucket - 1u) : cNow;
            if (hdr.sessionToken == 0u || (hdr.sessionToken != cNow && hdr.sessionToken != cPrev)) {
                ++m_impl->stats.droppedAuthPackets;
                continue;
            }
            if (auto exIt = m_impl->addrToPeer.find(key); exIt != m_impl->addrToPeer.end()) {
                auto& ep = m_impl->peers[exIt->second];
                if (m_impl->hasPsk && ep.remoteSenderSalt != 0u && pktSenderSalt != ep.remoteSenderSalt) {
                    ++m_impl->stats.droppedAuthPackets;
                    continue;
                }
                if (!m_impl->CheckAndAdvanceReplayWindow(ep, pktNonce)) {
                    continue;
                }
                ep.lastRxTime = m_impl->clockSec;
                m_impl->SendControlPacket(ep, WireMsgType::ConnectAccept, ep.peerId);
            } else {
                if (m_impl->peers.size() >= m_impl->maxClients) continue;
                const std::uint32_t cid = m_impl->nextClientId++;
                PeerState np;
                np.peerId = cid;
                np.addr = from;
                np.addrLen = fromLen;
                np.addrKey = key;
                np.handshakeComplete = true;
                np.sessionToken = GenerateRandom64();
                if (np.sessionToken == 0u) np.sessionToken = 0x123456789ABCDEF0ULL;
                np.remoteSenderSalt = m_impl->hasPsk ? pktSenderSalt : 0u;
                if (m_impl->hasPsk) {
                    np.maxRxNonce = pktNonce;
                    np.replayBitmap = 1ULL;
                }
                np.txSenderSalt = m_impl->AllocatePeerServerSalt();
                np.txNonceCounter = 1u;
                np.lastRxTime = m_impl->clockSec;
                m_impl->addrToPeer[key] = cid;
                m_impl->peers.emplace(cid, std::move(np));
                m_impl->PushEvent({NetEventType::Connected, cid, NetChannel::ReliableOrdered, {}});
                m_impl->SendControlPacket(m_impl->peers[cid], WireMsgType::ConnectAccept, cid);
            }
            continue;
        }

        auto keyIt = m_impl->addrToPeer.find(key);
        if (keyIt == m_impl->addrToPeer.end()) continue;
        auto peerIt = m_impl->peers.find(keyIt->second);
        if (peerIt == m_impl->peers.end()) continue;
        PeerState& peer = peerIt->second;

        if (msgType == WireMsgType::ConnectChallenge && m_impl->role == NetRole::Client) {
            if (!peer.handshakeComplete && hdr.sessionToken != 0u) {
                peer.challengeCookie = hdr.sessionToken;
                peer.lastRxTime = m_impl->clockSec;
                m_impl->SendControlPacket(peer, WireMsgType::ConnectChallengeResp, 0u, peer.challengeCookie);
            }
            continue;
        }

        if (msgType == WireMsgType::ConnectAccept && m_impl->role == NetRole::Client) {
            if (hdr.sessionToken == 0u) {
                ++m_impl->stats.droppedAuthPackets;
                continue;
            }
            if (!peer.handshakeComplete) {
                peer.handshakeComplete = true;
                peer.sessionToken = hdr.sessionToken;
                peer.remoteSenderSalt = m_impl->hasPsk ? pktSenderSalt : 0u;
                if (m_impl->hasPsk) {
                    peer.maxRxNonce = pktNonce;
                    peer.replayBitmap = 1ULL;
                }
                peer.lastRxTime = m_impl->clockSec;
                m_impl->localClientId = hdr.fragMsgId;
                m_impl->PushEvent({NetEventType::Connected, 0, NetChannel::ReliableOrdered, {}});
                m_impl->PumpOverflowQueue(peer);
            } else {
                if (m_impl->hasPsk && peer.remoteSenderSalt != 0u && pktSenderSalt != peer.remoteSenderSalt) {
                    ++m_impl->stats.droppedAuthPackets;
                    continue;
                }
                if (!m_impl->CheckAndAdvanceReplayWindow(peer, pktNonce)) continue;
                peer.lastRxTime = m_impl->clockSec;
            }
            continue;
        }

        if (!peer.handshakeComplete || hdr.sessionToken != peer.sessionToken ||
            (m_impl->hasPsk && peer.remoteSenderSalt != 0u && pktSenderSalt != peer.remoteSenderSalt)) {
            ++m_impl->stats.droppedAuthPackets;
            continue;
        }
        if (!m_impl->CheckAndAdvanceReplayWindow(peer, pktNonce)) {
            continue;
        }

        peer.lastRxTime = m_impl->clockSec;
        if ((hdr.flags & kFlagHasAck) != 0u) {
            m_impl->ProcessRemoteAcks(peer, hdr.cumAck, hdr.sackBits);
        }

        if (msgType == WireMsgType::Disconnect) {
            m_impl->PushEvent({NetEventType::Disconnected, peer.peerId, NetChannel::ReliableOrdered, {}});
            m_impl->addrToPeer.erase(peer.addrKey);
            m_impl->peers.erase(peerIt);
        } else if (msgType == WireMsgType::Unreliable) {
            if (!peer.hasUnreliableRx || SeqNewer(hdr.seq, peer.lastUnreliableRx)) {
                peer.hasUnreliableRx = true;
                peer.lastUnreliableRx = hdr.seq;
                m_impl->DeliverPayload(peer, NetChannel::UnreliableSequenced, hdr, body, bodySz);
            }
        } else if (msgType == WireMsgType::Reliable) {
            m_impl->HandleReliablePayload(peer, hdr, body, bodySz);
        }
    }

    // 超时清理、自适应 RTO 重传、握手重试与 ACK/心跳冲刷
    std::vector<std::uint32_t> timedOutPeers;
    for (auto& kv : m_impl->peers) {
        PeerState& peer = kv.second;

        // 可靠有序分片在 Peer 存活期间不因单包慢传或队头重传超时误弃；仅过期不可靠分片按 lastFragmentTime 清理
        for (auto fit = peer.fragBuffer.begin(); fit != peer.fragBuffer.end();) {
            if (fit->second.channel != NetChannel::ReliableOrdered &&
                m_impl->clockSec - fit->second.lastFragmentTime > static_cast<double>(m_impl->limits.fragmentTimeoutSec)) {
                fit = peer.fragBuffer.erase(fit);
            } else {
                ++fit;
            }
        }

        if (m_impl->clockSec - peer.lastRxTime > static_cast<double>(m_impl->peerTimeoutSec)) {
            timedOutPeers.push_back(kv.first);
            continue;
        }

        if (m_impl->role == NetRole::Client && !peer.handshakeComplete) {
            if (m_impl->clockSec - peer.lastHeartbeatTx > 0.1) {
                if (peer.challengeCookie != 0u) {
                    m_impl->SendControlPacket(peer, WireMsgType::ConnectChallengeResp, 0u, peer.challengeCookie);
                } else {
                    m_impl->SendControlPacket(peer, WireMsgType::ConnectReq);
                }
                peer.lastHeartbeatTx = m_impl->clockSec;
            }
            continue;
        }

        m_impl->PumpOverflowQueue(peer);

        const float baseRto = std::clamp(peer.srttSec + 4.0f * peer.rttvarSec, 0.05f, 1.0f);
        bool peerTooManyRetries = false;
        if (peer.inFlightCount > 0) {
            for (std::size_t k = 0; k < kReliableWindowSize; ++k) {
                const std::uint16_t seq = static_cast<std::uint16_t>(peer.oldestUnackedSeq + k);
                PendingReliableSlot& slot = peer.window[seq & (kReliableWindowSize - 1u)];
                if (!slot.active) continue;
                const std::uint32_t shift = std::min<std::uint32_t>(slot.retransmitCount, 4u);
                const float rto = std::min(1.0f, baseRto * static_cast<float>(1u << shift));
                if (m_impl->clockSec - slot.lastTxTime >= static_cast<double>(rto)) {
                    if (slot.retransmitCount >= kMaxRetransmitCount) {
                        peerTooManyRetries = true;
                        break;
                    }
                    ++slot.retransmitCount;
                    slot.lastTxTime = m_impl->clockSec;
                    m_impl->TransmitReliableSlot(peer, slot);
                }
            }
        }

        if (peerTooManyRetries) {
            timedOutPeers.push_back(kv.first);
            continue;
        }

        if (peer.ackDirty || (m_impl->clockSec - peer.lastHeartbeatTx >= 0.5)) {
            m_impl->SendControlPacket(peer, peer.ackDirty ? WireMsgType::AckOnly : WireMsgType::Heartbeat);
            peer.lastHeartbeatTx = m_impl->clockSec;
        }
    }

    for (std::uint32_t pid : timedOutPeers) {
        auto pit = m_impl->peers.find(pid);
        if (pit == m_impl->peers.end()) continue;
        m_impl->PushEvent({NetEventType::Disconnected, pit->second.peerId, NetChannel::ReliableOrdered, {}});
        m_impl->addrToPeer.erase(pit->second.addrKey);
        m_impl->peers.erase(pit);
    }

    // 定期清理过期 IP 速率表，防止长时间运行内存膨胀
    for (auto rit = m_impl->ipRateMap.begin(); rit != m_impl->ipRateMap.end(); ) {
        if (m_impl->clockSec - rit->second.windowStart > 10.0) rit = m_impl->ipRateMap.erase(rit);
        else ++rit;
    }
}

bool NetworkManager::SendToClient(std::uint32_t clientId, NetChannel channel, const std::uint8_t* data, std::size_t size) {
    if (m_impl->role != NetRole::Server) return false;
    if (!data && size > 0) return false;
    if (size > kMaxReassembledBytes || size > m_impl->limits.maxReassembledBytes) return false;
    auto it = m_impl->peers.find(clientId);
    if (it == m_impl->peers.end()) return false;
    auto sharedPayload = (size > 0) ? std::make_shared<const std::vector<std::uint8_t>>(data, data + size) : nullptr;
    return m_impl->QueuePacketToPeer(it->second, channel, sharedPayload);
}

bool NetworkManager::Broadcast(NetChannel channel, const std::uint8_t* data, std::size_t size, std::uint32_t excludeClientId) {
    if (m_impl->role != NetRole::Server) return false;
    if (!data && size > 0) return false;
    if (size > kMaxReassembledBytes || size > m_impl->limits.maxReassembledBytes) return false;
    if (channel == NetChannel::UnreliableSequenced &&
        size > std::min(kMaxMtuFragmentPayload, m_impl->limits.maxPacketBytes)) {
        return false;
    }

    // 所有接收者共享同一份载荷，避免 N 客户端重复复制 64KB 载荷
    auto sharedPayload = (size > 0) ? std::make_shared<const std::vector<std::uint8_t>>(data, data + size) : nullptr;
    bool allOk = true;
    for (auto& kv : m_impl->peers) {
        if (kv.first == excludeClientId) continue;
        allOk = m_impl->QueuePacketToPeer(kv.second, channel, sharedPayload) && allOk;
    }
    return allOk;
}

bool NetworkManager::SendToServer(NetChannel channel, const std::uint8_t* data, std::size_t size) {
    if (m_impl->role != NetRole::Client) return false;
    if (!data && size > 0) return false;
    if (size > kMaxReassembledBytes) return false;
    auto it = m_impl->peers.find(0);
    if (it == m_impl->peers.end()) return false;
    auto sharedPayload = (size > 0) ? std::make_shared<const std::vector<std::uint8_t>>(data, data + size) : nullptr;
    return m_impl->QueuePacketToPeer(it->second, channel, sharedPayload);
}

std::vector<NetEvent> NetworkManager::DrainEvents() {
    std::vector<NetEvent> out;
    out.reserve(m_impl->events.size());
    for (auto& ev : m_impl->events) {
        out.push_back(std::move(ev));
    }
    m_impl->events.clear();
    return out;
}

NetRole NetworkManager::GetRole() const noexcept { return m_impl->role; }
std::uint16_t NetworkManager::GetBoundPort() const noexcept { return m_impl->boundPort; }
std::uint32_t NetworkManager::GetLocalClientId() const noexcept { return m_impl->localClientId; }

std::size_t NetworkManager::GetConnectedPeerCount() const noexcept {
    std::size_t c = 0;
    for (const auto& kv : m_impl->peers) {
        if (kv.second.handshakeComplete) ++c;
    }
    return c;
}

float NetworkManager::GetPeerRttMs(std::uint32_t clientId) const noexcept {
    auto it = m_impl->peers.find(clientId);
    return (it != m_impl->peers.end()) ? it->second.rttMs : 0.0f;
}

std::size_t NetworkManager::GetUnackedCount(std::uint32_t clientId) const noexcept {
    auto it = m_impl->peers.find(clientId);
    if (it == m_impl->peers.end()) return 0u;
    return it->second.inFlightCount + it->second.sendOverflow.size();
}

void NetworkManager::SetPeerTimeoutSeconds(float seconds) noexcept {
    m_impl->peerTimeoutSec = std::max(0.1f, seconds);
}

void NetworkManager::SetLimits(const NetLimitsConfig& cfg) noexcept {
    m_impl->limits = cfg;
}

const NetLimitsConfig& NetworkManager::GetLimits() const noexcept {
    return m_impl->limits;
}

void NetworkManager::SetPreSharedKey(const std::array<std::uint8_t, 32>& key) noexcept {
    m_impl->psk = key;
    m_impl->hasPsk = true;
}

void NetworkManager::ClearPreSharedKey() noexcept {
    m_impl->psk.fill(0);
    m_impl->hasPsk = false;
}

void NetworkManager::SetFaultSimulation(const NetFaultConfig& cfg) noexcept {
    m_impl->faultCfg = cfg;
    m_impl->faultRng = (cfg.seed != 0u) ? cfg.seed : 1337u;
}

const NetStats& NetworkManager::GetStats() const noexcept {
    return m_impl->stats;
}

void NetworkManager::ResetStats() noexcept {
    m_impl->stats = {};
}

// ============================================================================
// SnapshotInterpolator & LagCompensator
// ============================================================================

void SnapshotInterpolator::PushSnapshot(std::uint64_t networkId, const PoseSnapshot& snap) {
    auto& dq = m_history[networkId];
    if (!dq.empty() && snap.timestamp <= dq.back().timestamp) return;
    dq.push_back(snap);
    while (dq.size() > 32) dq.pop_front();
}

bool SnapshotInterpolator::Sample(std::uint64_t networkId, double renderTime, Vec3& outPos, Quat& outRot) const {
    auto it = m_history.find(networkId);
    if (it == m_history.end() || it->second.empty()) return false;
    auto safeNormQuat = [](const Quat& q) noexcept -> Quat {
        const float l2 = glm::length2(q);
        return (std::isfinite(l2) && l2 > 1e-8f) ? glm::normalize(q) : Quat(1.0f, 0.0f, 0.0f, 0.0f);
    };
    const auto& dq = it->second;
    if (dq.size() == 1 || renderTime <= dq.front().timestamp) {
        outPos = dq.front().position;
        outRot = safeNormQuat(dq.front().rotation);
        return true;
    }
    if (renderTime >= dq.back().timestamp) {
        const auto& last = dq.back();
        const float dtExtra = static_cast<float>(std::min(renderTime - last.timestamp, 0.1));
        outPos = last.position + last.velocity * dtExtra;
        outRot = safeNormQuat(last.rotation);
        return true;
    }
    auto hi = std::upper_bound(
        dq.begin(), dq.end(), renderTime,
        [](double t, const PoseSnapshot& s) { return t < s.timestamp; }
    );
    if (hi == dq.begin()) {
        outPos = dq.front().position;
        outRot = safeNormQuat(dq.front().rotation);
        return true;
    }
    if (hi == dq.end()) {
        outPos = dq.back().position;
        outRot = safeNormQuat(dq.back().rotation);
        return true;
    }
    const auto& b = *hi;
    const auto& a = *(hi - 1);
    const double span = std::max(1e-6, b.timestamp - a.timestamp);
    const float alpha = static_cast<float>((renderTime - a.timestamp) / span);
    outPos = glm::mix(a.position, b.position, alpha);
    outRot = glm::slerp(safeNormQuat(a.rotation), safeNormQuat(b.rotation), alpha);
    return true;
}

void SnapshotInterpolator::RemoveEntity(std::uint64_t networkId) { m_history.erase(networkId); }

void SnapshotInterpolator::Clear() { m_history.clear(); }

namespace {

bool RayIntersectsAabb(const Vec3& orig, const Vec3& dir, const AABB& box, float maxDist, float& outT) {
    float tmin = 0.0f;
    float tmax = maxDist;
    for (int axis = 0; axis < 3; ++axis) {
        const float d = dir[axis];
        const float bMin = box.min[axis];
        const float bMax = box.max[axis];
        if (std::fabs(d) < 1e-6f) {
            if (orig[axis] < bMin || orig[axis] > bMax) return false;
        } else {
            float t1 = (bMin - orig[axis]) / d;
            float t2 = (bMax - orig[axis]) / d;
            if (t1 > t2) std::swap(t1, t2);
            tmin = std::max(tmin, t1);
            tmax = std::min(tmax, t2);
            if (tmin > tmax) return false;
        }
    }
    outT = tmin;
    return true;
}

bool RayIntersectsSphere(const Vec3& orig, const Vec3& dir, const Vec3& center, float radius, float maxDist, float& outT) {
    const Vec3 oc = orig - center;
    const float b = glm::dot(oc, dir);
    const float c = glm::dot(oc, oc) - radius * radius;
    if (c <= 0.0f) {
        outT = 0.0f;
        return true;
    }
    const float disc = b * b - c;
    if (disc < 0.0f) return false;
    const float t = -b - std::sqrt(disc);
    if (t < 0.0f || t > maxDist) return false;
    outT = t;
    return true;
}

} // namespace

void LagCompensator::RecordFrame(FrameRecord frame, double maxHistorySeconds) {
    // 按 networkId 排序以支持 O(log T) 二分匹配两帧同一目标
    std::sort(frame.targets.begin(), frame.targets.end(),
              [](const FrameRecord::TargetEntry& a, const FrameRecord::TargetEntry& b) {
                  return a.networkId < b.networkId;
              });
    m_frames.push_back(std::move(frame));
    const double cutoff = m_frames.back().serverTime - std::max(0.05, maxHistorySeconds);
    while (m_frames.size() > 2 && m_frames.front().serverTime < cutoff) {
        m_frames.pop_front();
    }
}

LagCompensator::RewindHit LagCompensator::RewindRaycast(
    double targetTime,
    const Vec3& origin,
    const Vec3& direction,
    float maxDistance,
    std::uint64_t ignoreId
) const {
    RewindHit best;
    best.distance = maxDistance;
    if (m_frames.empty()) return best;

    const float len = glm::length(direction);
    if (len < 1e-6f) return best;
    const Vec3 dir = direction / len;

    // 二分查找包裹 targetTime 的相邻两帧进行线性倒流插值
    const FrameRecord* f0 = &m_frames.front();
    const FrameRecord* f1 = &m_frames.back();
    if (targetTime <= f0->serverTime) {
        f1 = f0;
    } else if (targetTime >= f1->serverTime) {
        f0 = f1;
    } else {
        auto hi = std::upper_bound(
            m_frames.begin(), m_frames.end(), targetTime,
            [](double t, const FrameRecord& r) { return t < r.serverTime; }
        );
        if (hi != m_frames.begin() && hi != m_frames.end()) {
            f1 = &(*hi);
            f0 = &(*(hi - 1));
        }
    }

    const double span = std::max(1e-6, f1->serverTime - f0->serverTime);
    const float alpha = (f0 == f1) ? 0.0f : static_cast<float>((targetTime - f0->serverTime) / span);

    for (const auto& t0 : f0->targets) {
        if (t0.networkId == ignoreId) continue;
        AABB box = t0.bodyBox;
        Vec3 headPos = t0.headCenter;
        float headR = t0.headRadius;
        if (f0 != f1 && !f1->targets.empty()) {
            auto it1 = std::lower_bound(
                f1->targets.begin(), f1->targets.end(), t0.networkId,
                [](const FrameRecord::TargetEntry& e, std::uint64_t id) { return e.networkId < id; }
            );
            if (it1 != f1->targets.end() && it1->networkId == t0.networkId) {
                box.min = glm::mix(t0.bodyBox.min, it1->bodyBox.min, alpha);
                box.max = glm::mix(t0.bodyBox.max, it1->bodyBox.max, alpha);
                headPos = glm::mix(t0.headCenter, it1->headCenter, alpha);
                headR = t0.headRadius + (it1->headRadius - t0.headRadius) * alpha;
            }
        }

        float th = 0.0f;
        if (headR > 0.0f && RayIntersectsSphere(origin, dir, headPos, headR, best.distance, th)) {
            best.hit = true;
            best.networkId = t0.networkId;
            best.distance = th;
            best.hitPoint = origin + dir * th;
            best.headshot = true;
            continue;
        }
        float tb = 0.0f;
        if (box.valid && RayIntersectsAabb(origin, dir, box, best.distance, tb)) {
            best.hit = true;
            best.networkId = t0.networkId;
            best.distance = tb;
            best.hitPoint = origin + dir * tb;
            best.headshot = false;
        }
    }
    return best;
}

void LagCompensator::Clear() { m_frames.clear(); }

} // namespace vipterra
