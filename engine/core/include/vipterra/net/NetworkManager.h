#pragma once
/**
 * @file NetworkManager.h
 * @brief 跨平台低延迟 UDP 多人联机网络系统（Minecraft 区块同步 & PUBG 百人战术竞技底座）
 * @details
 *  核心特性：
 *   - 跨平台非阻塞 UDP 套接字（Windows 使用 PImpl 内部 WinSock2，POSIX 使用 BSD socket，严禁头文件污染）；
 *   - 双传输通道：
 *       1. UnreliableSequenced（60Hz 状态快照：自动丢弃乱序旧包）；
 *       2. ReliableOrdered（64 位滑动 SACK + 累计确认 + 自适应 RTO 重传 + 最大 64KB 自动分片重组）；
 *   - 提供 ByteWriter/ByteReader 二进制流工具；
 *   - 内置 SnapshotInterpolator 客户端实体平滑插值缓冲与 LagCompensator 服务端历史倒流命中回溯。
 */

#include "vipterra/core/Types.h"
#include "vipterra/ecs/Entity.h"

#include <array>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace vipterra {

enum class NetRole : std::uint8_t {
    Offline = 0,
    Server  = 1,
    Client  = 2
};

enum class NetChannel : std::uint8_t {
    UnreliableSequenced = 0,
    ReliableOrdered     = 1
};

enum class NetEventType : std::uint8_t {
    Connected    = 0,
    Disconnected = 1,
    Packet       = 2
};

struct NetEvent {
    NetEventType type = NetEventType::Packet;
    std::uint32_t peerId = 0; // Server 收包时表示 ClientId；Client 恒为 0
    NetChannel channel = NetChannel::UnreliableSequenced;
    std::vector<std::uint8_t> payload;
};

/// 网络背压、包长与速率限制配置
struct NetLimitsConfig {
    std::size_t maxPendingReliable = 512u;
    std::size_t maxSendOverflow = 256u;
    std::size_t maxPacketBytes = 1232u;
    std::size_t maxReassembledBytes = 65536u;
    std::uint32_t maxConnectsPerIpPerSec = 16u;
    float fragmentTimeoutSec = 2.0f;
};

/// 确定性网络故障注入配置（用于丢包/乱序/重复/篡改自动化压力测试）
struct NetFaultConfig {
    bool enabled = false;
    float dropRate = 0.0f;
    float duplicateRate = 0.0f;
    float reorderRate = 0.0f;
    float corruptRate = 0.0f;
    float delayMs = 0.0f;
    std::uint32_t seed = 1337u;
};

/// 网络收发与安全丢弃统计
struct NetStats {
    std::uint64_t txPackets = 0;
    std::uint64_t rxPackets = 0;
    std::uint64_t droppedBackpressure = 0;
    std::uint64_t droppedRateLimit = 0;
    std::uint64_t droppedAuthPackets = 0;
    std::uint64_t droppedMalformed = 0;
    std::uint64_t droppedReplay = 0;
};

/// 轻量字节流写入器
class ByteWriter {
public:
    void WriteU8(std::uint8_t v);
    void WriteU16(std::uint16_t v);
    void WriteU32(std::uint32_t v);
    void WriteI32(std::int32_t v);
    void WriteF32(float v);
    void WriteF64(double v);
    void WriteVec3(const Vec3& v);
    void WriteQuat(const Quat& q);
    void WriteString(const std::string& s);
    void WriteBytes(const std::uint8_t* data, std::size_t size);

    const std::vector<std::uint8_t>& Data() const noexcept { return m_buf; }
    std::vector<std::uint8_t> Take() noexcept { return std::move(m_buf); }

private:
    std::vector<std::uint8_t> m_buf;
};

/// 带越界保护的字节流读取器
class ByteReader {
public:
    ByteReader(const std::uint8_t* data, std::size_t size) : m_data(data), m_size(size) {}

    bool ReadU8(std::uint8_t& v);
    bool ReadU16(std::uint16_t& v);
    bool ReadU32(std::uint32_t& v);
    bool ReadI32(std::int32_t& v);
    bool ReadF32(float& v);
    bool ReadF64(double& v);
    bool ReadVec3(Vec3& v);
    bool ReadQuat(Quat& q);
    bool ReadString(std::string& s);
    bool ReadBytes(std::uint8_t* outData, std::size_t size);

    std::size_t Remaining() const noexcept { return (m_offset <= m_size) ? (m_size - m_offset) : 0; }

private:
    const std::uint8_t* m_data = nullptr;
    std::size_t m_size = 0;
    std::size_t m_offset = 0;
};

class NetworkManager {
public:
    NetworkManager();
    ~NetworkManager();

    NetworkManager(const NetworkManager&) = delete;
    NetworkManager& operator=(const NetworkManager&) = delete;

    /// 启动权威服务器（port=0 时由系统分配临时空闲端口，便于测试与多开房间）
    bool StartServer(std::uint16_t port, std::uint32_t maxClients = 100);

    /// 作为客户端连接远程或本机服务器
    bool Connect(const std::string& host, std::uint16_t port);

    /// 断开全部连接并释放 UDP 套接字
    void Disconnect();

    /// 收发包处理、握手应答、超时重传与保活心跳（每帧调用）
    void Poll(float deltaTime);

    bool SendToClient(std::uint32_t clientId, NetChannel channel, const std::uint8_t* data, std::size_t size);
    bool Broadcast(NetChannel channel, const std::uint8_t* data, std::size_t size, std::uint32_t excludeClientId = 0);
    bool SendToServer(NetChannel channel, const std::uint8_t* data, std::size_t size);

    std::vector<NetEvent> DrainEvents();

    NetRole GetRole() const noexcept;
    std::uint16_t GetBoundPort() const noexcept;
    std::uint32_t GetLocalClientId() const noexcept;
    std::size_t GetConnectedPeerCount() const noexcept;
    float GetPeerRttMs(std::uint32_t clientId = 0) const noexcept;
    std::size_t GetUnackedCount(std::uint32_t clientId = 0) const noexcept;
    void SetPeerTimeoutSeconds(float seconds) noexcept;

    void SetLimits(const NetLimitsConfig& cfg) noexcept;
    const NetLimitsConfig& GetLimits() const noexcept;
    void SetPreSharedKey(const std::array<std::uint8_t, 32>& key) noexcept;
    void ClearPreSharedKey() noexcept;
    void SetFaultSimulation(const NetFaultConfig& cfg) noexcept;
    const NetStats& GetStats() const noexcept;
    void ResetStats() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

/// 客户端实体状态快照平滑插值器（消除网络抖动）
class SnapshotInterpolator {
public:
    struct PoseSnapshot {
        double timestamp = 0.0;
        Vec3 position{0.0f};
        Quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
        Vec3 velocity{0.0f};
    };

    void PushSnapshot(std::uint64_t networkId, const PoseSnapshot& snap);
    bool Sample(std::uint64_t networkId, double renderTime, Vec3& outPos, Quat& outRot) const;
    void RemoveEntity(std::uint64_t networkId);
    void Clear();

private:
    std::unordered_map<std::uint64_t, std::deque<PoseSnapshot>> m_history;
};

/// 服务端延迟补偿命中回溯器（PUBG 射击按客户端 RTT 回退玩家历史包围盒与爆头球体）
class LagCompensator {
public:
    struct FrameRecord {
        double serverTime = 0.0;
        struct TargetEntry {
            std::uint64_t networkId = 0;
            AABB bodyBox;
            Vec3 headCenter{0.0f};
            float headRadius = 0.14f;
        };
        std::vector<TargetEntry> targets;
    };

    struct RewindHit {
        bool hit = false;
        std::uint64_t networkId = 0;
        Vec3 hitPoint{0.0f};
        float distance = 0.0f;
        bool headshot = false;
    };

    void RecordFrame(FrameRecord frame, double maxHistorySeconds = 1.5);
    RewindHit RewindRaycast(double targetTime, const Vec3& origin, const Vec3& direction, float maxDistance = 500.0f, std::uint64_t ignoreId = 0) const;
    void Clear();

private:
    std::deque<FrameRecord> m_frames;
};

} // namespace vipterra
