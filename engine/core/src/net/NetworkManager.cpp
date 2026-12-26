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
#include <cmath>
#include <cstring>
#include <deque>
#include <limits>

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
constexpr std::uint8_t kProtoVersion = 2u;
constexpr std::size_t kWireHeaderSize = 32u;
constexpr std::size_t kMaxMtuFragmentPayload = 1100u;
constexpr std::size_t kMaxReassembledBytes = 65536u;
constexpr std::size_t kMaxFragmentsPerMsg = 64u;
constexpr std::size_t kReliableWindowSize = 64u;
constexpr std::size_t kMaxPendingFragMsgsPerPeer = 16u;
constexpr std::size_t kMaxQueuedEvents = 2048u;
constexpr double kFragAssemblyTtlSec = 2.0;
constexpr std::uint32_t kMaxRetransmitCount = 12u;

constexpr std::uint8_t kFlagFragmented = 1u << 0;
constexpr std::uint8_t kFlagHasAck     = 1u << 1;

enum class WireMsgType : std::uint8_t {
    ConnectReq    = 1,
    ConnectAccept = 2,
    Disconnect    = 3,
    Heartbeat     = 4,
    Unreliable    = 5,
    Reliable      = 6,
    AckOnly       = 7
};

// 显式小端编解码的 32 字节协议头（消除 #pragma pack 未对齐访问并支持 64 位 SACK + CRC32）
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
    WriteLE32(dst + 28, 0u);
    if (body && bodySize > 0) {
        std::memcpy(dst + kWireHeaderSize, body, bodySize);
    }
    const std::uint32_t crc = ComputeCrc32(dst, kWireHeaderSize + bodySize);
    WriteLE32(dst + 28, crc);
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
        outHdr.type > static_cast<std::uint8_t>(WireMsgType::AckOnly)) {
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
    outHdr.crc32 = ReadLE32(rxBuf + 28);

    if (outHdr.payloadLen > kMaxMtuFragmentPayload) return false;
    if (kWireHeaderSize + static_cast<std::size_t>(outHdr.payloadLen) != rxLen) return false;

    // 校验整包 CRC32（计算前将 crc 字段位置置零）
    WriteLE32(rxBuf + 28, 0u);
    const std::uint32_t actualCrc = ComputeCrc32(rxBuf, rxLen);
    WriteLE32(rxBuf + 28, outHdr.crc32);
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
    std::array<std::uint8_t, kWireHeaderSize + kMaxMtuFragmentPayload> txScratch{};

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
        const int sent = sendto(sock, reinterpret_cast<const char*>(data), static_cast<int>(size), 0,
                                reinterpret_cast<const sockaddr*>(&addr), addrLen);
        if (sent < 0) {
            const int err = LastSocketError();
            if (!IsSocketWouldBlock(err)) {
                VIPTERRA_LOG_WARN("Net", "sendto failed (err=", err, ", bytes=", size, ")");
            }
        }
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

    void SendControlPacket(PeerState& peer, WireMsgType type, std::uint32_t fragMsgId = 0) {
        WireHeader hdr{};
        hdr.magic = kProtoMagic;
        hdr.version = kProtoVersion;
        hdr.type = static_cast<std::uint8_t>(type);
        hdr.flags = peer.handshakeComplete ? kFlagHasAck : 0u;
        hdr.cumAck = ComputePeerCumAck(peer);
        hdr.sackBits = ComputePeerSackBits(peer);
        hdr.fragMsgId = fragMsgId;
        EncodeWireHeaderAndCrc(txScratch.data(), hdr, nullptr, 0);
        SendRaw(peer.addr, peer.addrLen, txScratch.data(), kWireHeaderSize);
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
        const std::uint8_t* bodyPtr = (slot.sharedPayload && slot.payloadSize > 0)
            ? (slot.sharedPayload->data() + slot.payloadOffset)
            : nullptr;
        EncodeWireHeaderAndCrc(txScratch.data(), hdr, bodyPtr, slot.payloadSize);
        SendRaw(peer.addr, peer.addrLen, txScratch.data(), kWireHeaderSize + slot.payloadSize);
        peer.ackDirty = false;
        peer.rxReliableSinceAck = 0;
    }

    void PumpOverflowQueue(PeerState& peer) {
        while (peer.inFlightCount < kReliableWindowSize && !peer.sendOverflow.empty()) {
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

        for (std::size_t i = 0; i < kReliableWindowSize; ++i) {
            PendingReliableSlot& slot = peer.window[i];
            if (!slot.active) continue;

            bool acked = false;
            if (slot.seq == cumAck || SeqNewer(cumAck, slot.seq)) {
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
        if (size > kMaxReassembledBytes) return false;

        if (channel == NetChannel::UnreliableSequenced) {
            if (size > kMaxMtuFragmentPayload) return false;
            WireHeader hdr{};
            hdr.magic = kProtoMagic;
            hdr.version = kProtoVersion;
            hdr.type = static_cast<std::uint8_t>(WireMsgType::Unreliable);
            hdr.flags = peer.handshakeComplete ? kFlagHasAck : 0u;
            hdr.seq = peer.nextUnreliableTx++;
            hdr.cumAck = ComputePeerCumAck(peer);
            hdr.sackBits = ComputePeerSackBits(peer);
            const std::uint8_t* bodyPtr = (size > 0) ? sharedPayload->data() : nullptr;
            EncodeWireHeaderAndCrc(txScratch.data(), hdr, bodyPtr, size);
            SendRaw(peer.addr, peer.addrLen, txScratch.data(), kWireHeaderSize + size);
            return true;
        }

        // ReliableOrdered：支持超大包自动分片（最大 64KB，最多 64 片，与 64 位 SACK 精确对齐）
        const std::uint8_t fragCount = static_cast<std::uint8_t>(
            std::max<std::size_t>(1u, (size + kMaxMtuFragmentPayload - 1u) / kMaxMtuFragmentPayload)
        );
        const std::uint32_t msgId = (fragCount > 1u) ? nextFragMsgId++ : 0u;
        const std::uint8_t flags = (fragCount > 1u) ? kFlagFragmented : 0u;

        for (std::uint8_t fi = 0; fi < fragCount; ++fi) {
            const std::size_t off = static_cast<std::size_t>(fi) * kMaxMtuFragmentPayload;
            const std::size_t chunkSz = std::min(kMaxMtuFragmentPayload, size - off);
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
        }

        FragAssembly& asmState = it->second;
        if (asmState.expectedCount != hdr.fragCount) {
            return;
        }

        const std::uint64_t bit = 1ULL << hdr.fragIdx;
        if ((asmState.receivedMask & bit) == 0ULL) {
            if (asmState.totalBytes + bodySz > kMaxReassembledBytes) {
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
                auto& entry = peer.outOfOrderReliable[hdr.seq];
                if (entry.body.empty() && entry.hdr.seq != hdr.seq) {
                    entry.hdr = hdr;
                    entry.body.assign(body, body + bodySz);
                } else if (peer.outOfOrderReliable.find(hdr.seq) == peer.outOfOrderReliable.end()) {
                    OutOfOrderPacket pkt;
                    pkt.hdr = hdr;
                    pkt.body.assign(body, body + bodySz);
                    peer.outOfOrderReliable.emplace(hdr.seq, std::move(pkt));
                }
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
            if (IsSocketConnReset(err)) continue; // Windows UDP 对端不可达 ICMP 错误，继续读取后续包
            break;
        }
        if (n < static_cast<int>(kWireHeaderSize)) {
            continue; // 畸形短包不能中断后续正常队列读取
        }

        WireHeader hdr{};
        if (!DecodeAndValidateWireHeader(rxBuf, static_cast<std::size_t>(n), hdr)) {
            continue;
        }

        const EndpointKey key = EndpointKey::FromSockAddr(from);
        const WireMsgType msgType = static_cast<WireMsgType>(hdr.type);
        const std::uint8_t* body = rxBuf + kWireHeaderSize;
        const std::size_t bodySz = static_cast<std::size_t>(hdr.payloadLen);

        if (m_impl->role == NetRole::Server && msgType == WireMsgType::ConnectReq) {
            auto keyIt = m_impl->addrToPeer.find(key);
            std::uint32_t cid = 0;
            if (keyIt == m_impl->addrToPeer.end()) {
                if (m_impl->peers.size() >= m_impl->maxClients) continue;
                cid = m_impl->nextClientId++;
                PeerState np;
                np.peerId = cid;
                np.addr = from;
                np.addrLen = fromLen;
                np.addrKey = key;
                np.handshakeComplete = true;
                np.lastRxTime = m_impl->clockSec;
                m_impl->addrToPeer[key] = cid;
                m_impl->peers.emplace(cid, std::move(np));
                m_impl->PushEvent({NetEventType::Connected, cid, NetChannel::ReliableOrdered, {}});
            } else {
                cid = keyIt->second;
                m_impl->peers[cid].lastRxTime = m_impl->clockSec;
            }
            m_impl->SendControlPacket(m_impl->peers[cid], WireMsgType::ConnectAccept, cid);
            continue;
        }

        auto keyIt = m_impl->addrToPeer.find(key);
        if (keyIt == m_impl->addrToPeer.end()) continue;
        auto peerIt = m_impl->peers.find(keyIt->second);
        if (peerIt == m_impl->peers.end()) continue;
        PeerState& peer = peerIt->second;
        peer.lastRxTime = m_impl->clockSec;
        if ((hdr.flags & kFlagHasAck) != 0u) {
            m_impl->ProcessRemoteAcks(peer, hdr.cumAck, hdr.sackBits);
        }

        if (msgType == WireMsgType::ConnectAccept && m_impl->role == NetRole::Client) {
            if (!peer.handshakeComplete) {
                peer.handshakeComplete = true;
                m_impl->localClientId = hdr.fragMsgId;
                m_impl->PushEvent({NetEventType::Connected, 0, NetChannel::ReliableOrdered, {}});
                m_impl->PumpOverflowQueue(peer);
            }
        } else if (msgType == WireMsgType::Disconnect) {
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

        // 清理过期的未完成分片重组槽
        for (auto fit = peer.fragBuffer.begin(); fit != peer.fragBuffer.end();) {
            if (m_impl->clockSec - fit->second.createdTime > kFragAssemblyTtlSec) {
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
                m_impl->SendControlPacket(peer, WireMsgType::ConnectReq);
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
                const float rto = baseRto * static_cast<float>(1u << shift);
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
}

bool NetworkManager::SendToClient(std::uint32_t clientId, NetChannel channel, const std::uint8_t* data, std::size_t size) {
    if (m_impl->role != NetRole::Server) return false;
    if (!data && size > 0) return false;
    if (size > kMaxReassembledBytes) return false;
    auto it = m_impl->peers.find(clientId);
    if (it == m_impl->peers.end()) return false;
    auto sharedPayload = (size > 0) ? std::make_shared<const std::vector<std::uint8_t>>(data, data + size) : nullptr;
    return m_impl->QueuePacketToPeer(it->second, channel, sharedPayload);
}

bool NetworkManager::Broadcast(NetChannel channel, const std::uint8_t* data, std::size_t size, std::uint32_t excludeClientId) {
    if (m_impl->role != NetRole::Server) return false;
    if (!data && size > 0) return false;
    if (size > kMaxReassembledBytes) return false;
    if (channel == NetChannel::UnreliableSequenced && size > kMaxMtuFragmentPayload) return false;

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
    const auto& dq = it->second;
    if (dq.size() == 1 || renderTime <= dq.front().timestamp) {
        outPos = dq.front().position;
        outRot = dq.front().rotation;
        return true;
    }
    if (renderTime >= dq.back().timestamp) {
        const auto& last = dq.back();
        const float dtExtra = static_cast<float>(std::min(renderTime - last.timestamp, 0.1));
        outPos = last.position + last.velocity * dtExtra;
        outRot = last.rotation;
        return true;
    }
    auto hi = std::upper_bound(
        dq.begin(), dq.end(), renderTime,
        [](double t, const PoseSnapshot& s) { return t < s.timestamp; }
    );
    if (hi == dq.begin()) {
        outPos = dq.front().position;
        outRot = dq.front().rotation;
        return true;
    }
    if (hi == dq.end()) {
        outPos = dq.back().position;
        outRot = dq.back().rotation;
        return true;
    }
    const auto& b = *hi;
    const auto& a = *(hi - 1);
    const double span = std::max(1e-6, b.timestamp - a.timestamp);
    const float alpha = static_cast<float>((renderTime - a.timestamp) / span);
    outPos = glm::mix(a.position, b.position, alpha);
    outRot = glm::slerp(glm::normalize(a.rotation), glm::normalize(b.rotation), alpha);
    return true;
}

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
