/**
 * @file NetworkManager.cpp
 * @brief 跨平台非阻塞 UDP 多人联机网络系统、可靠滑动 ACK、64KB 分片重组与延迟补偿实现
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
#include <cmath>
#include <cstring>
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
// UDP 'VTNT' 协议与可靠传输层
// ============================================================================

namespace {

constexpr std::uint32_t kProtoMagic = 0x544E5456u; // 'VTNT'
constexpr std::size_t kMaxMtuFragmentPayload = 1100;
constexpr std::size_t kMaxReassembledBytes = 65536;
constexpr float kRetransmitRto = 0.08f;

enum class WireMsgType : std::uint8_t {
    ConnectReq    = 1,
    ConnectAccept = 2,
    Disconnect    = 3,
    Heartbeat     = 4,
    Unreliable    = 5,
    Reliable      = 6,
    AckOnly       = 7
};

#pragma pack(push, 1)
struct WireHeader {
    std::uint32_t magic;
    std::uint8_t type;
    std::uint8_t flags;     // bit0: fragmented
    std::uint16_t seq;      // 通道序号或 ACK 最新序号
    std::uint16_t ack;      // 对端收到的最新可靠包序号
    std::uint32_t ackBits;  // ack 之前 32 个可靠包位掩码
    std::uint32_t fragMsgId;
    std::uint16_t fragIdx;
    std::uint16_t fragCount;
};
#pragma pack(pop)

inline bool SeqNewer(std::uint16_t a, std::uint16_t b) noexcept {
    return ((a > b) && (a - b <= 32768u)) || ((a < b) && (b - a > 32768u));
}

#ifdef _WIN32
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidSock = INVALID_SOCKET;
void CloseNativeSocket(NativeSocket s) { if (s != INVALID_SOCKET) closesocket(s); }
void SetNonBlocking(NativeSocket s) { u_long mode = 1; ioctlsocket(s, FIONBIO, &mode); }
#else
using NativeSocket = int;
constexpr NativeSocket kInvalidSock = -1;
void CloseNativeSocket(NativeSocket s) { if (s >= 0) close(s); }
void SetNonBlocking(NativeSocket s) {
    const int flags = fcntl(s, F_GETFL, 0);
    if (flags >= 0) fcntl(s, F_SETFL, flags | O_NONBLOCK);
}
#endif

struct PendingReliable {
    std::uint16_t seq = 0;
    std::vector<std::uint8_t> packetBytes;
    double sendTime = 0.0;
    double lastTxTime = 0.0;
};

struct FragAssembly {
    std::uint16_t expectedCount = 0;
    std::uint16_t receivedCount = 0;
    std::vector<std::vector<std::uint8_t>> chunks;
    double createdTime = 0.0;
};

struct PeerState {
    std::uint32_t peerId = 0;
    sockaddr_storage addr{};
    int addrLen = 0;
    std::string addrKey;
    bool handshakeComplete = false;

    std::uint16_t nextUnreliableTx = 1;
    std::uint16_t lastUnreliableRx = 0;

    std::uint16_t nextReliableTx = 1;
    std::uint16_t nextOrderedDeliver = 1;
    std::uint16_t remoteLastReliableRx = 0;
    std::uint32_t remoteAckBits = 0;
    bool ackDirty = false;

    std::vector<PendingReliable> unacked;
    std::unordered_map<std::uint16_t, std::vector<std::uint8_t>> outOfOrderReliable;
    std::unordered_map<std::uint32_t, FragAssembly> fragBuffer;

    float rttMs = 20.0f;
    double lastRxTime = 0.0;
    double lastHeartbeatTx = 0.0;
};

std::string MakeAddrKey(const sockaddr_storage& sa) {
    char host[INET6_ADDRSTRLEN]{};
    std::uint16_t port = 0;
    if (sa.ss_family == AF_INET) {
        const auto* s4 = reinterpret_cast<const sockaddr_in*>(&sa);
        inet_ntop(AF_INET, &s4->sin_addr, host, sizeof(host));
        port = ntohs(s4->sin_port);
    } else if (sa.ss_family == AF_INET6) {
        const auto* s6 = reinterpret_cast<const sockaddr_in6*>(&sa);
        inet_ntop(AF_INET6, &s6->sin6_addr, host, sizeof(host));
        port = ntohs(s6->sin6_port);
    }
    return std::string(host) + ":" + std::to_string(port);
}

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

#ifdef _WIN32
    bool wsaStarted = false;
#endif

    std::unordered_map<std::uint32_t, PeerState> peers;
    std::unordered_map<std::string, std::uint32_t> addrToPeer;
    std::vector<NetEvent> events;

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

    void SendRaw(const sockaddr_storage& addr, int addrLen, const std::uint8_t* data, std::size_t size) {
        if (sock == kInvalidSock || !data || size == 0) return;
        sendto(sock, reinterpret_cast<const char*>(data), static_cast<int>(size), 0,
               reinterpret_cast<const sockaddr*>(&addr), addrLen);
    }

    void RecordReliableRxAck(PeerState& peer, std::uint16_t seq) {
        if (peer.remoteLastReliableRx == 0) {
            peer.remoteLastReliableRx = seq;
            peer.remoteAckBits = 0;
        } else if (SeqNewer(seq, peer.remoteLastReliableRx)) {
            const std::uint16_t diff = static_cast<std::uint16_t>(seq - peer.remoteLastReliableRx);
            peer.remoteAckBits = (diff < 32u) ? ((peer.remoteAckBits << diff) | (1u << (diff - 1u))) : 0u;
            peer.remoteLastReliableRx = seq;
        } else {
            const std::uint16_t diff = static_cast<std::uint16_t>(peer.remoteLastReliableRx - seq);
            if (diff >= 1u && diff <= 32u) {
                peer.remoteAckBits |= (1u << (diff - 1u));
            }
        }
        peer.ackDirty = true;
    }

    void ProcessRemoteAcks(PeerState& peer, std::uint16_t ack, std::uint32_t ackBits) {
        if (ack == 0) return;
        for (auto it = peer.unacked.begin(); it != peer.unacked.end();) {
            bool acked = false;
            if (it->seq == ack) {
                acked = true;
            } else if (SeqNewer(ack, it->seq)) {
                const std::uint16_t diff = static_cast<std::uint16_t>(ack - it->seq);
                if (diff >= 1u && diff <= 32u && (ackBits & (1u << (diff - 1u))) != 0u) {
                    acked = true;
                }
            }
            if (acked) {
                const float sampleRtt = static_cast<float>((clockSec - it->sendTime) * 1000.0);
                peer.rttMs = peer.rttMs * 0.85f + std::max(0.1f, sampleRtt) * 0.15f;
                it = peer.unacked.erase(it);
            } else {
                ++it;
            }
        }
    }

    bool QueuePacketToPeer(PeerState& peer, NetChannel channel, const std::uint8_t* data, std::size_t size) {
        if (!data && size > 0) return false;
        if (size > kMaxReassembledBytes) return false;

        if (channel == NetChannel::UnreliableSequenced) {
            if (size > kMaxMtuFragmentPayload) return false;
            WireHeader hdr{};
            hdr.magic = kProtoMagic;
            hdr.type = static_cast<std::uint8_t>(WireMsgType::Unreliable);
            hdr.seq = peer.nextUnreliableTx++;
            if (peer.nextUnreliableTx == 0) peer.nextUnreliableTx = 1;
            hdr.ack = peer.remoteLastReliableRx;
            hdr.ackBits = peer.remoteAckBits;
            std::vector<std::uint8_t> pkt(sizeof(WireHeader) + size);
            std::memcpy(pkt.data(), &hdr, sizeof(hdr));
            if (size > 0) std::memcpy(pkt.data() + sizeof(hdr), data, size);
            SendRaw(peer.addr, peer.addrLen, pkt.data(), pkt.size());
            return true;
        }

        // ReliableOrdered：支持超大包自动分片（最大 64KB，用于区块 RLE 与关卡全量同步）
        const std::uint16_t fragCount = static_cast<std::uint16_t>(
            std::max<std::size_t>(1u, (size + kMaxMtuFragmentPayload - 1u) / kMaxMtuFragmentPayload)
        );
        const std::uint32_t msgId = (fragCount > 1u) ? nextFragMsgId++ : 0u;
        for (std::uint16_t fi = 0; fi < fragCount; ++fi) {
            const std::size_t off = static_cast<std::size_t>(fi) * kMaxMtuFragmentPayload;
            const std::size_t chunkSz = std::min(kMaxMtuFragmentPayload, size - off);
            WireHeader hdr{};
            hdr.magic = kProtoMagic;
            hdr.type = static_cast<std::uint8_t>(WireMsgType::Reliable);
            hdr.flags = (fragCount > 1u) ? 1u : 0u;
            hdr.seq = peer.nextReliableTx++;
            if (peer.nextReliableTx == 0) peer.nextReliableTx = 1;
            hdr.ack = peer.remoteLastReliableRx;
            hdr.ackBits = peer.remoteAckBits;
            hdr.fragMsgId = msgId;
            hdr.fragIdx = fi;
            hdr.fragCount = fragCount;

            std::vector<std::uint8_t> pkt(sizeof(WireHeader) + chunkSz);
            std::memcpy(pkt.data(), &hdr, sizeof(hdr));
            if (chunkSz > 0) std::memcpy(pkt.data() + sizeof(hdr), data + off, chunkSz);

            SendRaw(peer.addr, peer.addrLen, pkt.data(), pkt.size());
            peer.unacked.push_back(PendingReliable{hdr.seq, std::move(pkt), clockSec, clockSec});
        }
        return true;
    }

    void DeliverPayload(PeerState& peer, NetChannel ch, const WireHeader& hdr, const std::uint8_t* body, std::size_t bodySz) {
        if ((hdr.flags & 1u) == 0u || hdr.fragCount <= 1u) {
            events.push_back({NetEventType::Packet, peer.peerId, ch, std::vector<std::uint8_t>(body, body + bodySz)});
            return;
        }
        auto& asmState = peer.fragBuffer[hdr.fragMsgId];
        if (asmState.expectedCount == 0) {
            asmState.expectedCount = hdr.fragCount;
            asmState.chunks.resize(hdr.fragCount);
            asmState.createdTime = clockSec;
        }
        if (hdr.fragIdx < asmState.expectedCount && asmState.chunks[hdr.fragIdx].empty()) {
            asmState.chunks[hdr.fragIdx].assign(body, body + bodySz);
            ++asmState.receivedCount;
        }
        if (asmState.receivedCount == asmState.expectedCount) {
            std::vector<std::uint8_t> merged;
            for (const auto& c : asmState.chunks) {
                merged.insert(merged.end(), c.begin(), c.end());
            }
            peer.fragBuffer.erase(hdr.fragMsgId);
            events.push_back({NetEventType::Packet, peer.peerId, ch, std::move(merged)});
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
    serverPeer.addrKey = MakeAddrKey(serverPeer.addr);
    serverPeer.lastRxTime = m_impl->clockSec;

    m_impl->role = NetRole::Client;
    m_impl->localClientId = 0;
    m_impl->addrToPeer[serverPeer.addrKey] = 0;
    m_impl->peers.emplace(0, std::move(serverPeer));

    // 发送初始握手请求
    WireHeader req{};
    req.magic = kProtoMagic;
    req.type = static_cast<std::uint8_t>(WireMsgType::ConnectReq);
    m_impl->SendRaw(m_impl->peers[0].addr, m_impl->peers[0].addrLen, reinterpret_cast<const std::uint8_t*>(&req), sizeof(req));
    return true;
}

void NetworkManager::Disconnect() {
    if (m_impl->sock != kInvalidSock) {
        for (const auto& kv : m_impl->peers) {
            WireHeader bye{};
            bye.magic = kProtoMagic;
            bye.type = static_cast<std::uint8_t>(WireMsgType::Disconnect);
            m_impl->SendRaw(kv.second.addr, kv.second.addrLen, reinterpret_cast<const std::uint8_t*>(&bye), sizeof(bye));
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
        if (n < static_cast<int>(sizeof(WireHeader))) break;

        WireHeader hdr{};
        std::memcpy(&hdr, rxBuf, sizeof(WireHeader));
        if (hdr.magic != kProtoMagic) continue;

        const std::string key = MakeAddrKey(from);
        const WireMsgType msgType = static_cast<WireMsgType>(hdr.type);
        const std::uint8_t* body = rxBuf + sizeof(WireHeader);
        const std::size_t bodySz = static_cast<std::size_t>(n) - sizeof(WireHeader);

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
                m_impl->events.push_back({NetEventType::Connected, cid, NetChannel::ReliableOrdered, {}});
            } else {
                cid = keyIt->second;
            }
            WireHeader accept{};
            accept.magic = kProtoMagic;
            accept.type = static_cast<std::uint8_t>(WireMsgType::ConnectAccept);
            accept.fragMsgId = cid;
            m_impl->SendRaw(from, fromLen, reinterpret_cast<const std::uint8_t*>(&accept), sizeof(accept));
            continue;
        }

        auto keyIt = m_impl->addrToPeer.find(key);
        if (keyIt == m_impl->addrToPeer.end()) continue;
        auto peerIt = m_impl->peers.find(keyIt->second);
        if (peerIt == m_impl->peers.end()) continue;
        PeerState& peer = peerIt->second;
        peer.lastRxTime = m_impl->clockSec;
        m_impl->ProcessRemoteAcks(peer, hdr.ack, hdr.ackBits);

        if (msgType == WireMsgType::ConnectAccept && m_impl->role == NetRole::Client) {
            if (!peer.handshakeComplete) {
                peer.handshakeComplete = true;
                m_impl->localClientId = hdr.fragMsgId;
                m_impl->events.push_back({NetEventType::Connected, 0, NetChannel::ReliableOrdered, {}});
            }
        } else if (msgType == WireMsgType::Disconnect) {
            m_impl->events.push_back({NetEventType::Disconnected, peer.peerId, NetChannel::ReliableOrdered, {}});
            m_impl->addrToPeer.erase(peer.addrKey);
            m_impl->peers.erase(peerIt);
        } else if (msgType == WireMsgType::Unreliable) {
            if (peer.lastUnreliableRx == 0 || SeqNewer(hdr.seq, peer.lastUnreliableRx)) {
                peer.lastUnreliableRx = hdr.seq;
                m_impl->DeliverPayload(peer, NetChannel::UnreliableSequenced, hdr, body, bodySz);
            }
        } else if (msgType == WireMsgType::Reliable) {
            m_impl->RecordReliableRxAck(peer, hdr.seq);
            if (hdr.seq == peer.nextOrderedDeliver) {
                m_impl->DeliverPayload(peer, NetChannel::ReliableOrdered, hdr, body, bodySz);
                ++peer.nextOrderedDeliver;
                if (peer.nextOrderedDeliver == 0) peer.nextOrderedDeliver = 1;
                while (true) {
                    auto oit = peer.outOfOrderReliable.find(peer.nextOrderedDeliver);
                    if (oit == peer.outOfOrderReliable.end()) break;
                    WireHeader oh{};
                    std::memcpy(&oh, oit->second.data(), sizeof(WireHeader));
                    const std::uint8_t* ob = oit->second.data() + sizeof(WireHeader);
                    const std::size_t os = oit->second.size() - sizeof(WireHeader);
                    m_impl->DeliverPayload(peer, NetChannel::ReliableOrdered, oh, ob, os);
                    peer.outOfOrderReliable.erase(oit);
                    ++peer.nextOrderedDeliver;
                    if (peer.nextOrderedDeliver == 0) peer.nextOrderedDeliver = 1;
                }
            } else if (SeqNewer(hdr.seq, peer.nextOrderedDeliver)) {
                peer.outOfOrderReliable.try_emplace(hdr.seq, rxBuf, rxBuf + n);
            }
        }
    }

    // 超时重传、握手重试与 ACK/心跳冲刷
    for (auto& kv : m_impl->peers) {
        PeerState& peer = kv.second;
        if (m_impl->role == NetRole::Client && !peer.handshakeComplete) {
            if (m_impl->clockSec - peer.lastHeartbeatTx > 0.1) {
                WireHeader req{};
                req.magic = kProtoMagic;
                req.type = static_cast<std::uint8_t>(WireMsgType::ConnectReq);
                m_impl->SendRaw(peer.addr, peer.addrLen, reinterpret_cast<const std::uint8_t*>(&req), sizeof(req));
                peer.lastHeartbeatTx = m_impl->clockSec;
            }
            continue;
        }

        for (auto& pend : peer.unacked) {
            if (m_impl->clockSec - pend.lastTxTime >= kRetransmitRto) {
                // 更新头部的最新 ACK 捎带信息后重发
                WireHeader h{};
                std::memcpy(&h, pend.packetBytes.data(), sizeof(WireHeader));
                h.ack = peer.remoteLastReliableRx;
                h.ackBits = peer.remoteAckBits;
                std::memcpy(pend.packetBytes.data(), &h, sizeof(WireHeader));
                m_impl->SendRaw(peer.addr, peer.addrLen, pend.packetBytes.data(), pend.packetBytes.size());
                pend.lastTxTime = m_impl->clockSec;
                peer.ackDirty = false;
            }
        }

        if (peer.ackDirty || (m_impl->clockSec - peer.lastHeartbeatTx >= 0.5)) {
            WireHeader ackPkt{};
            ackPkt.magic = kProtoMagic;
            ackPkt.type = static_cast<std::uint8_t>(peer.ackDirty ? WireMsgType::AckOnly : WireMsgType::Heartbeat);
            ackPkt.ack = peer.remoteLastReliableRx;
            ackPkt.ackBits = peer.remoteAckBits;
            m_impl->SendRaw(peer.addr, peer.addrLen, reinterpret_cast<const std::uint8_t*>(&ackPkt), sizeof(ackPkt));
            peer.ackDirty = false;
            peer.lastHeartbeatTx = m_impl->clockSec;
        }
    }
}

bool NetworkManager::SendToClient(std::uint32_t clientId, NetChannel channel, const std::uint8_t* data, std::size_t size) {
    if (m_impl->role != NetRole::Server) return false;
    auto it = m_impl->peers.find(clientId);
    if (it == m_impl->peers.end()) return false;
    return m_impl->QueuePacketToPeer(it->second, channel, data, size);
}

bool NetworkManager::Broadcast(NetChannel channel, const std::uint8_t* data, std::size_t size, std::uint32_t excludeClientId) {
    if (m_impl->role != NetRole::Server) return false;
    bool allOk = true;
    for (auto& kv : m_impl->peers) {
        if (kv.first == excludeClientId) continue;
        allOk = m_impl->QueuePacketToPeer(kv.second, channel, data, size) && allOk;
    }
    return allOk;
}

bool NetworkManager::SendToServer(NetChannel channel, const std::uint8_t* data, std::size_t size) {
    if (m_impl->role != NetRole::Client) return false;
    auto it = m_impl->peers.find(0);
    if (it == m_impl->peers.end()) return false;
    return m_impl->QueuePacketToPeer(it->second, channel, data, size);
}

std::vector<NetEvent> NetworkManager::DrainEvents() {
    std::vector<NetEvent> out;
    out.swap(m_impl->events);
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
        outPos = dq.back().position;
        outRot = dq.back().rotation;
        return true;
    }
    for (std::size_t i = 0; i + 1 < dq.size(); ++i) {
        const auto& a = dq[i];
        const auto& b = dq[i + 1];
        if (renderTime >= a.timestamp && renderTime <= b.timestamp) {
            const double span = std::max(1e-6, b.timestamp - a.timestamp);
            const float alpha = static_cast<float>((renderTime - a.timestamp) / span);
            outPos = glm::mix(a.position, b.position, alpha);
            outRot = glm::slerp(glm::normalize(a.rotation), glm::normalize(b.rotation), alpha);
            return true;
        }
    }
    return false;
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

    // 查找包裹 targetTime 的相邻两帧进行线性倒流插值
    const FrameRecord* f0 = &m_frames.front();
    const FrameRecord* f1 = &m_frames.back();
    if (targetTime <= f0->serverTime) {
        f1 = f0;
    } else if (targetTime >= f1->serverTime) {
        f0 = f1;
    } else {
        for (std::size_t i = 0; i + 1 < m_frames.size(); ++i) {
            if (targetTime >= m_frames[i].serverTime && targetTime <= m_frames[i + 1].serverTime) {
                f0 = &m_frames[i];
                f1 = &m_frames[i + 1];
                break;
            }
        }
    }

    const double span = std::max(1e-6, f1->serverTime - f0->serverTime);
    const float alpha = (f0 == f1) ? 0.0f : static_cast<float>((targetTime - f0->serverTime) / span);

    for (const auto& t0 : f0->targets) {
        if (t0.networkId == ignoreId) continue;
        AABB box = t0.bodyBox;
        Vec3 headPos = t0.headCenter;
        float headR = t0.headRadius;
        if (f0 != f1) {
            for (const auto& t1 : f1->targets) {
                if (t1.networkId == t0.networkId) {
                    box.min = glm::mix(t0.bodyBox.min, t1.bodyBox.min, alpha);
                    box.max = glm::mix(t0.bodyBox.max, t1.bodyBox.max, alpha);
                    headPos = glm::mix(t0.headCenter, t1.headCenter, alpha);
                    headR = t0.headRadius + (t1.headRadius - t0.headRadius) * alpha;
                    break;
                }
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
