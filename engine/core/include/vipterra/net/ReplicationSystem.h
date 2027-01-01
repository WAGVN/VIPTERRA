#pragma once
/**
 * @file ReplicationSystem.h
 * @brief 权威多人复制层（空间 AOI 兴趣管理、优先级带宽预算、基线增量快照、客户端预测和解与延迟补偿）
 */

#include "vipterra/core/Types.h"
#include "vipterra/net/NetworkManager.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace vipterra {

struct ReplicatedEntityState {
    std::uint32_t netId = 0;
    Vec3 position{0.0f};
    Quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
    Vec3 velocity{0.0f};
    std::uint32_t lastProcessedInputSeq = 0;
    std::uint16_t flags = 0;
};

struct ClientInputCmd {
    std::uint32_t seq = 0;
    float dt = 1.0f / 60.0f;
    Vec3 moveDir{0.0f};
    bool jump = false;
};

struct ReplicationConfig {
    float tickRateHz = 30.0f;
    float aoiRadius = 80.0f;
    float spatialCellSize = 32.0f;
    std::size_t maxBytesPerClientPerTick = 1200u;
    float moveSpeed = 6.0f;
};

/// 客户端与服务端共享的确定性移动步进函数（保证预测与权威仿真一致）
void SimulateMoveStep(ReplicatedEntityState& state, const ClientInputCmd& cmd, float moveSpeed) noexcept;

/// 权威服务端复制管理器
class ReplicationServer {
public:
    void Configure(const ReplicationConfig& cfg) noexcept { m_cfg = cfg; }
    const ReplicationConfig& GetConfig() const noexcept { return m_cfg; }

    void RegisterEntity(const ReplicatedEntityState& state);
    void UnregisterEntity(std::uint32_t netId);
    void BindClientAvatar(std::uint32_t clientId, std::uint32_t netId);

    const ReplicatedEntityState* GetEntityState(std::uint32_t netId) const;
    std::size_t GetLastTickBytesSent(std::uint32_t clientId) const;
    double GetServerTime() const noexcept { return m_serverTime; }

    /// 推进服务端固定 tick 复制：处理客户端输入、记录延迟补偿历史、按空间 AOI 与带宽预算下发增量快照
    void Step(NetworkManager& net, float deltaTime);

    /// 按客户端 RTT 回溯历史包围盒执行权威命中校验
    LagCompensator::RewindHit ValidateHitRewind(
        float clientRttMs,
        const Vec3& origin,
        const Vec3& direction,
        float maxDistance = 500.0f,
        std::uint64_t ignoreNetId = 0
    ) const;

    void Clear();

private:
    struct SentSnapshot {
        std::uint32_t tick = 0;
        std::vector<std::pair<std::uint32_t, ReplicatedEntityState>> states;
    };

    struct ClientRepState {
        std::uint32_t avatarNetId = 0;
        std::unordered_map<std::uint32_t, ReplicatedEntityState> baselines; // 仅存放客户端已 ACK 的权威基线
        std::unordered_map<std::uint32_t, float> priorityAccum;
        std::unordered_set<std::uint32_t> activeAoi;
        std::deque<SentSnapshot> sentSnapshots;
        std::size_t lastTickBytesSent = 0;
        std::uint32_t lastInputSeq = 0;
        std::uint32_t lastAckedSnapshotTick = 0;
        float inputDtBudgetUsed = 0.0f;
        std::uint32_t inputsThisTick = 0;
    };

    static void AckClientSnapshot(
        ClientRepState& cli,
        std::uint32_t ackedTick,
        const std::unordered_map<std::uint32_t, ReplicatedEntityState>& entities
    );

    ReplicationConfig m_cfg;
    double m_serverTime = 0.0;
    float m_tickAccum = 0.0f;
    std::uint32_t m_serverTick = 0;
    std::unordered_map<std::uint32_t, ReplicatedEntityState> m_entities;
    std::unordered_map<std::uint32_t, ClientRepState> m_clients;
    LagCompensator m_lagComp;
};

/// 预测与和解客户端复制管理器
class ReplicationClient {
public:
    void Configure(const ReplicationConfig& cfg) noexcept { m_cfg = cfg; }
    void SetLocalPosition(const Vec3& pos) noexcept {
        m_localState.position = pos;
        m_authoritativeLocalState.position = pos;
    }

    /// 缓冲并本地预测一条输入指令，同时发送至服务端
    void SendInput(NetworkManager& net, const ClientInputCmd& cmd);

    /// 接收服务端增量快照并执行权威状态和解（回滚至服务端已确认序列号并重放未确认输入）
    void Step(NetworkManager& net, float deltaTime);

    const ReplicatedEntityState& GetLocalState() const noexcept { return m_localState; }
    std::uint32_t GetLocalNetId() const noexcept { return m_localNetId; }
    bool HasRemoteEntity(std::uint32_t netId) const;
    bool SampleRemoteEntity(std::uint32_t netId, double renderTime, Vec3& outPos, Quat& outRot) const;
    std::size_t GetRemoteEntityCount() const noexcept { return m_remoteStates.size(); }
    std::size_t GetUnackedInputCount() const noexcept { return m_unackedInputs.size(); }
    double GetLastServerTime() const noexcept { return m_lastServerTime; }

    void Clear();

private:
    ReplicationConfig m_cfg;
    std::uint32_t m_localNetId = 0;
    ReplicatedEntityState m_localState;
    ReplicatedEntityState m_authoritativeLocalState;
    bool m_hasAuthoritativeLocal = false;
    std::deque<ClientInputCmd> m_unackedInputs;
    std::unordered_map<std::uint32_t, ReplicatedEntityState> m_remoteStates;
    std::unordered_map<std::uint32_t, std::uint32_t> m_remoteLastTick;
    SnapshotInterpolator m_interpolator;
    std::uint32_t m_lastServerTick = 0;
    double m_lastServerTime = 0.0;
};

} // namespace vipterra
