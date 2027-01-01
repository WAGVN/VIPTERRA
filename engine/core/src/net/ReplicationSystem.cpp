/**
 * @file ReplicationSystem.cpp
 * @brief 权威多人复制层实现（空间网格 AOI、优先级带宽调度、增量压缩与客户端预测和解）
 */

#include "vipterra/net/ReplicationSystem.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace vipterra {
namespace {

constexpr std::uint8_t kRepMsgClientInput = 1u;
constexpr std::uint8_t kRepMsgSnapshot    = 2u;
constexpr std::uint8_t kRepMsgDespawn     = 3u;
constexpr std::uint8_t kRepMsgSnapshotAck = 4u;

constexpr std::uint8_t kMaskPos   = 0x01u;
constexpr std::uint8_t kMaskRot   = 0x02u;
constexpr std::uint8_t kMaskVel   = 0x04u;
constexpr std::uint8_t kMaskFlags = 0x08u;

inline std::uint64_t PackAoiCell(int gx, int gz) noexcept {
    return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(gx)) << 32) | static_cast<std::uint32_t>(gz);
}

inline bool IsFiniteVec3(const Vec3& v) noexcept {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

inline bool IsFiniteQuat(const Quat& q) noexcept {
    return std::isfinite(q.w) && std::isfinite(q.x) && std::isfinite(q.y) && std::isfinite(q.z);
}

} // namespace

void SimulateMoveStep(ReplicatedEntityState& state, const ClientInputCmd& cmd, float moveSpeed) noexcept {
    const float safeSpeed = std::isfinite(moveSpeed) ? moveSpeed : 0.0f;
    Vec3 dir = IsFiniteVec3(cmd.moveDir) ? cmd.moveDir : Vec3(0.0f);
    dir.y = 0.0f;
    const float len2 = glm::length2(dir);
    if (len2 > 1.0f) {
        dir /= std::sqrt(len2);
    }
    const float dt = std::isfinite(cmd.dt) ? std::clamp(cmd.dt, 0.0f, 0.1f) : 0.0f;
    state.velocity = dir * safeSpeed;
    state.position += state.velocity * dt;
    state.lastProcessedInputSeq = cmd.seq;
}

void ReplicationServer::RegisterEntity(const ReplicatedEntityState& state) {
    m_entities[state.netId] = state;
}

void ReplicationServer::UnregisterEntity(std::uint32_t netId) {
    m_entities.erase(netId);
    for (auto& [cid, cli] : m_clients) {
        cli.baselines.erase(netId);
        cli.priorityAccum.erase(netId);
        for (auto& snap : cli.sentSnapshots) {
            snap.states.erase(
                std::remove_if(snap.states.begin(), snap.states.end(),
                    [netId](const auto& pair) { return pair.first == netId; }),
                snap.states.end()
            );
        }
    }
}

void ReplicationServer::BindClientAvatar(std::uint32_t clientId, std::uint32_t netId) {
    m_clients[clientId].avatarNetId = netId;
}

const ReplicatedEntityState* ReplicationServer::GetEntityState(std::uint32_t netId) const {
    auto it = m_entities.find(netId);
    return (it != m_entities.end()) ? &it->second : nullptr;
}

std::size_t ReplicationServer::GetLastTickBytesSent(std::uint32_t clientId) const {
    auto it = m_clients.find(clientId);
    return (it != m_clients.end()) ? it->second.lastTickBytesSent : 0u;
}

void ReplicationServer::AckClientSnapshot(
    ClientRepState& cli,
    std::uint32_t ackedTick,
    const std::unordered_map<std::uint32_t, ReplicatedEntityState>& entities
) {
    if (ackedTick <= cli.lastAckedSnapshotTick) return;
    cli.lastAckedSnapshotTick = ackedTick;
    for (const auto& snap : cli.sentSnapshots) {
        if (snap.tick == ackedTick) {
            for (const auto& [nid, st] : snap.states) {
                if (cli.activeAoi.find(nid) != cli.activeAoi.end() &&
                    entities.find(nid) != entities.end()) {
                    cli.baselines[nid] = st;
                }
            }
            break;
        }
    }
    while (!cli.sentSnapshots.empty() && cli.sentSnapshots.front().tick <= ackedTick) {
        cli.sentSnapshots.pop_front();
    }
}

void ReplicationServer::Step(NetworkManager& net, float deltaTime) {
    m_serverTime += static_cast<double>(std::max(0.0f, deltaTime));
    m_tickAccum += std::max(0.0f, deltaTime);
    const float tickStep = 1.0f / std::max(1.0f, m_cfg.tickRateHz);
    const float maxInputDtPerTick = std::max(0.2f, tickStep * 4.0f);

    // 1. 消费客户端输入、快照 ACK 与连接事件
    for (const NetEvent& ev : net.DrainEvents()) {
        if (ev.type == NetEventType::Connected) {
            (void)m_clients[ev.peerId];
        } else if (ev.type == NetEventType::Disconnected) {
            m_clients.erase(ev.peerId);
        } else if (ev.type == NetEventType::Packet && !ev.payload.empty()) {
            ByteReader br(ev.payload.data(), ev.payload.size());
            std::uint8_t msgType = 0;
            if (!br.ReadU8(msgType)) continue;
            if (msgType == kRepMsgClientInput) {
                ClientInputCmd cmd;
                std::uint8_t jumpU8 = 0;
                std::uint32_t clientLastTick = 0;
                if (!br.ReadU32(cmd.seq) || !br.ReadF32(cmd.dt) || !br.ReadVec3(cmd.moveDir) || !br.ReadU8(jumpU8)) {
                    continue;
                }
                if (!std::isfinite(cmd.dt) || !IsFiniteVec3(cmd.moveDir)) {
                    continue;
                }
                cmd.jump = (jumpU8 != 0);
                cmd.dt = std::clamp(cmd.dt, 0.0f, 0.1f);
                auto& cli = m_clients[ev.peerId];
                if (br.ReadU32(clientLastTick)) {
                    AckClientSnapshot(cli, clientLastTick, m_entities);
                }
                if (cmd.seq > cli.lastInputSeq &&
                    cli.inputsThisTick < 16u &&
                    (cli.inputDtBudgetUsed + cmd.dt) <= maxInputDtPerTick) {
                    cli.lastInputSeq = cmd.seq;
                    cli.inputDtBudgetUsed += cmd.dt;
                    ++cli.inputsThisTick;
                    if (auto eIt = m_entities.find(cli.avatarNetId); eIt != m_entities.end()) {
                        SimulateMoveStep(eIt->second, cmd, m_cfg.moveSpeed);
                    }
                }
            } else if (msgType == kRepMsgSnapshotAck) {
                std::uint32_t ackedTick = 0;
                if (br.ReadU32(ackedTick)) {
                    AckClientSnapshot(m_clients[ev.peerId], ackedTick, m_entities);
                }
            }
        }
    }

    if (m_tickAccum < tickStep) return;

    while (m_tickAccum >= tickStep) {
        m_tickAccum -= tickStep;
        ++m_serverTick;
    }
    for (auto& [_, cli] : m_clients) {
        cli.inputDtBudgetUsed = 0.0f;
        cli.inputsThisTick = 0u;
    }

    // 2. 记录本 tick 延迟补偿历史帧
    LagCompensator::FrameRecord rec;
    rec.serverTime = m_serverTime;
    rec.targets.reserve(m_entities.size());
    for (const auto& [nid, st] : m_entities) {
        LagCompensator::FrameRecord::TargetEntry te;
        te.networkId = nid;
        te.bodyBox = AABB{st.position - Vec3(0.4f, 0.0f, 0.4f), st.position + Vec3(0.4f, 1.8f, 0.4f), true};
        te.headCenter = st.position + Vec3(0.0f, 1.6f, 0.0f);
        te.headRadius = 0.22f;
        rec.targets.push_back(te);
    }
    m_lagComp.RecordFrame(std::move(rec), 1.5);

    // 3. 构建空间网格索引以加速每客户端 AOI 查询
    const float cellSz = std::max(4.0f, m_cfg.spatialCellSize);
    std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> grid;
    for (const auto& [nid, st] : m_entities) {
        const int gx = static_cast<int>(std::floor(st.position.x / cellSz));
        const int gz = static_cast<int>(std::floor(st.position.z / cellSz));
        grid[PackAoiCell(gx, gz)].push_back(nid);
    }

    const float aoiR = std::max(4.0f, m_cfg.aoiRadius);
    const float aoiR2 = aoiR * aoiR;
    const int cellRad = static_cast<int>(std::ceil(aoiR / cellSz));

    // 4. 按客户端空间 AOI + 优先级累计 + 带宽预算下发增量快照
    for (auto& [clientId, cli] : m_clients) {
        Vec3 focusPos(0.0f);
        bool hasFocus = false;
        if (auto avIt = m_entities.find(cli.avatarNetId); avIt != m_entities.end()) {
            focusPos = avIt->second.position;
            hasFocus = true;
        }

        std::unordered_set<std::uint32_t> visibleNow;
        if (hasFocus) {
            const std::uint64_t gridChecks = static_cast<std::uint64_t>(2 * cellRad + 1) * static_cast<std::uint64_t>(2 * cellRad + 1);
            if (gridChecks > m_entities.size()) {
                for (const auto& [nid, st] : m_entities) {
                    if (nid == cli.avatarNetId || glm::length2(st.position - focusPos) <= aoiR2) {
                        visibleNow.insert(nid);
                    }
                }
            } else {
                const int cx = static_cast<int>(std::floor(focusPos.x / cellSz));
                const int cz = static_cast<int>(std::floor(focusPos.z / cellSz));
                for (int dz = -cellRad; dz <= cellRad; ++dz) {
                    for (int dx = -cellRad; dx <= cellRad; ++dx) {
                        auto gIt = grid.find(PackAoiCell(cx + dx, cz + dz));
                        if (gIt == grid.end()) continue;
                        for (std::uint32_t nid : gIt->second) {
                            const auto& st = m_entities.at(nid);
                            if (nid == cli.avatarNetId || glm::length2(st.position - focusPos) <= aoiR2) {
                                visibleNow.insert(nid);
                            }
                        }
                    }
                }
            }
        } else {
            for (const auto& [nid, _] : m_entities) visibleNow.insert(nid);
        }

        // 通知已离开 AOI 或被销毁的实体（附带 serverTick 并同步清理在途快照记录防延迟 ACK 复活基线）
        for (auto it = cli.activeAoi.begin(); it != cli.activeAoi.end(); ) {
            if (visibleNow.find(*it) == visibleNow.end()) {
                const std::uint32_t deadNid = *it;
                ByteWriter dw;
                dw.WriteU8(kRepMsgDespawn);
                dw.WriteU32(deadNid);
                dw.WriteU32(m_serverTick);
                net.SendToClient(clientId, NetChannel::ReliableOrdered, dw.Data().data(), dw.Data().size());
                cli.baselines.erase(deadNid);
                cli.priorityAccum.erase(deadNid);
                for (auto& snap : cli.sentSnapshots) {
                    snap.states.erase(
                        std::remove_if(snap.states.begin(), snap.states.end(),
                            [deadNid](const auto& pair) { return pair.first == deadNid; }),
                        snap.states.end()
                    );
                }
                it = cli.activeAoi.erase(it);
            } else {
                ++it;
            }
        }

        struct Cand {
            std::uint32_t netId = 0;
            float prio = 0.0f;
            std::uint8_t mask = 0;
        };
        std::vector<Cand> cands;
        cands.reserve(visibleNow.size());

        for (std::uint32_t nid : visibleNow) {
            cli.activeAoi.insert(nid);
            const auto& cur = m_entities.at(nid);
            auto bIt = cli.baselines.find(nid);
            std::uint8_t mask = 0;
            if (bIt == cli.baselines.end()) {
                mask = kMaskPos | kMaskRot | kMaskVel | kMaskFlags;
            } else {
                const auto& base = bIt->second;
                if (glm::length2(cur.position - base.position) > 1e-6f) mask |= kMaskPos;
                if (std::abs(glm::dot(cur.rotation, base.rotation)) < 0.9999f) mask |= kMaskRot;
                if (glm::length2(cur.velocity - base.velocity) > 1e-6f) mask |= kMaskVel;
                if (cur.flags != base.flags) mask |= kMaskFlags;
            }
            float& p = cli.priorityAccum[nid];
            if (nid == cli.avatarNetId) {
                p = 1e6f;
            } else if (mask != 0) {
                p = std::min(p + 10.0f, 10000.0f);
            }
            if (mask != 0 || nid == cli.avatarNetId) {
                cands.push_back({nid, p, mask});
            }
        }

        std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) {
            return a.prio > b.prio;
        });

        // 打包快照，严格遵守 maxBytesPerClientPerTick 带宽上限；仅将待确认状态记入 sentSnapshots
        ByteWriter bw;
        bw.WriteU8(kRepMsgSnapshot);
        bw.WriteU32(m_serverTick);
        bw.WriteF64(m_serverTime);
        bw.WriteU32(cli.avatarNetId);
        bw.WriteU32(cli.lastInputSeq);
        const std::size_t countPos = bw.Data().size();
        bw.WriteU16(0u);

        SentSnapshot sentRecord;
        sentRecord.tick = m_serverTick;
        std::uint16_t packedCount = 0;
        const std::size_t budget = std::max<std::size_t>(64u, m_cfg.maxBytesPerClientPerTick);
        for (const Cand& c : cands) {
            ByteWriter item;
            item.WriteU32(c.netId);
            item.WriteU8(c.mask);
            const auto& cur = m_entities.at(c.netId);
            if (c.mask & kMaskPos) item.WriteVec3(cur.position);
            if (c.mask & kMaskRot) item.WriteQuat(cur.rotation);
            if (c.mask & kMaskVel) item.WriteVec3(cur.velocity);
            if (c.mask & kMaskFlags) item.WriteU16(cur.flags);

            if (bw.Data().size() + item.Data().size() > budget) {
                break;
            }
            bw.WriteBytes(item.Data().data(), item.Data().size());
            sentRecord.states.emplace_back(c.netId, cur);
            cli.priorityAccum[c.netId] = 0.0f;
            ++packedCount;
        }

        if (packedCount > 0 || cli.avatarNetId != 0) {
            if (!sentRecord.states.empty()) {
                if (cli.sentSnapshots.size() >= 32u) cli.sentSnapshots.pop_front();
                cli.sentSnapshots.push_back(std::move(sentRecord));
            }
            std::vector<std::uint8_t> pkt = bw.Take();
            pkt[countPos + 0] = static_cast<std::uint8_t>(packedCount & 0xFFu);
            pkt[countPos + 1] = static_cast<std::uint8_t>((packedCount >> 8) & 0xFFu);
            cli.lastTickBytesSent = pkt.size();
            net.SendToClient(clientId, NetChannel::UnreliableSequenced, pkt.data(), pkt.size());
        } else {
            cli.lastTickBytesSent = 0;
        }
    }
}

LagCompensator::RewindHit ReplicationServer::ValidateHitRewind(
    float clientRttMs,
    const Vec3& origin,
    const Vec3& direction,
    float maxDistance,
    std::uint64_t ignoreNetId
) const {
    const double oneWaySec = static_cast<double>(std::max(0.0f, clientRttMs)) * 0.0005;
    const double targetTime = std::max(0.0, m_serverTime - oneWaySec);
    return m_lagComp.RewindRaycast(targetTime, origin, direction, maxDistance, ignoreNetId);
}

void ReplicationServer::Clear() {
    m_entities.clear();
    m_clients.clear();
    m_lagComp.Clear();
    m_serverTime = 0.0;
    m_tickAccum = 0.0f;
    m_serverTick = 0;
}

void ReplicationClient::SendInput(NetworkManager& net, const ClientInputCmd& cmd) {
    while (m_unackedInputs.size() >= 256u) {
        m_unackedInputs.pop_front();
    }
    m_unackedInputs.push_back(cmd);
    SimulateMoveStep(m_localState, cmd, m_cfg.moveSpeed);

    ByteWriter bw;
    bw.WriteU8(kRepMsgClientInput);
    bw.WriteU32(cmd.seq);
    bw.WriteF32(cmd.dt);
    bw.WriteVec3(cmd.moveDir);
    bw.WriteU8(cmd.jump ? 1u : 0u);
    bw.WriteU32(m_lastServerTick);
    net.SendToServer(NetChannel::UnreliableSequenced, bw.Data().data(), bw.Data().size());
}

void ReplicationClient::Step(NetworkManager& net, float) {
    for (const NetEvent& ev : net.DrainEvents()) {
        if (ev.type != NetEventType::Packet || ev.payload.empty()) continue;
        ByteReader br(ev.payload.data(), ev.payload.size());
        std::uint8_t msgType = 0;
        if (!br.ReadU8(msgType)) continue;

        if (msgType == kRepMsgDespawn) {
            std::uint32_t nid = 0;
            if (br.ReadU32(nid)) {
                std::uint32_t despawnTick = m_lastServerTick;
                (void)br.ReadU32(despawnTick);
                auto ltIt = m_remoteLastTick.find(nid);
                if (ltIt == m_remoteLastTick.end() || despawnTick >= ltIt->second) {
                    m_remoteStates.erase(nid);
                    m_remoteLastTick.erase(nid);
                    m_interpolator.RemoveEntity(nid);
                }
            }
        } else if (msgType == kRepMsgSnapshot) {
            std::uint32_t serverTick = 0;
            double serverTimeD = 0.0;
            std::uint32_t avatarNetId = 0;
            std::uint32_t lastAckedSeq = 0;
            std::uint16_t count = 0;
            if (!br.ReadU32(serverTick) || !br.ReadF64(serverTimeD) ||
                !br.ReadU32(avatarNetId) || !br.ReadU32(lastAckedSeq) || !br.ReadU16(count)) {
                continue;
            }
            if (!std::isfinite(serverTimeD)) continue;
            if (serverTick <= m_lastServerTick) continue;
            m_lastServerTick = serverTick;
            m_lastServerTime = serverTimeD;
            m_localNetId = avatarNetId;

            // 回传轻量级快照确认，驱使服务端基线推进与丢包增量补发
            ByteWriter ackBw;
            ackBw.WriteU8(kRepMsgSnapshotAck);
            ackBw.WriteU32(serverTick);
            net.SendToServer(NetChannel::UnreliableSequenced, ackBw.Data().data(), ackBw.Data().size());

            bool localUpdated = false;
            ReplicatedEntityState authLocal = m_authoritativeLocalState;

            for (std::uint16_t i = 0; i < count; ++i) {
                std::uint32_t nid = 0;
                std::uint8_t mask = 0;
                if (!br.ReadU32(nid) || !br.ReadU8(mask)) break;

                ReplicatedEntityState decoded{};
                if (nid == m_localNetId) {
                    decoded = authLocal;
                } else if (auto rIt = m_remoteStates.find(nid); rIt != m_remoteStates.end()) {
                    decoded = rIt->second;
                }
                decoded.netId = nid;
                if ((mask & kMaskPos) && !br.ReadVec3(decoded.position)) break;
                if ((mask & kMaskRot) && !br.ReadQuat(decoded.rotation)) break;
                if ((mask & kMaskVel) && !br.ReadVec3(decoded.velocity)) break;
                if ((mask & kMaskFlags) && !br.ReadU16(decoded.flags)) break;

                if (!IsFiniteVec3(decoded.position) || !IsFiniteQuat(decoded.rotation) || !IsFiniteVec3(decoded.velocity)) {
                    continue;
                }

                if (nid == m_localNetId) {
                    authLocal = decoded;
                    localUpdated = true;
                } else {
                    m_remoteStates[nid] = decoded;
                    m_remoteLastTick[nid] = serverTick;
                    SnapshotInterpolator::PoseSnapshot snap;
                    snap.timestamp = m_lastServerTime;
                    snap.position = decoded.position;
                    snap.rotation = decoded.rotation;
                    snap.velocity = decoded.velocity;
                    m_interpolator.PushSnapshot(nid, snap);
                }
            }

            if (localUpdated) {
                // 仅当收到服务端包含本地实体更新时丢弃已确认输入；基于持久权威态重放未确认输入完成和解
                while (!m_unackedInputs.empty() && m_unackedInputs.front().seq <= lastAckedSeq) {
                    m_unackedInputs.pop_front();
                }
                m_authoritativeLocalState = authLocal;
                m_hasAuthoritativeLocal = true;
                m_localState = m_authoritativeLocalState;
                for (const ClientInputCmd& pending : m_unackedInputs) {
                    SimulateMoveStep(m_localState, pending, m_cfg.moveSpeed);
                }
            }
        }
    }
}

bool ReplicationClient::HasRemoteEntity(std::uint32_t netId) const {
    return m_remoteStates.find(netId) != m_remoteStates.end();
}

bool ReplicationClient::SampleRemoteEntity(std::uint32_t netId, double renderTime, Vec3& outPos, Quat& outRot) const {
    return m_interpolator.Sample(netId, renderTime, outPos, outRot);
}

void ReplicationClient::Clear() {
    m_localNetId = 0;
    m_localState = ReplicatedEntityState{};
    m_authoritativeLocalState = ReplicatedEntityState{};
    m_hasAuthoritativeLocal = false;
    m_unackedInputs.clear();
    m_remoteStates.clear();
    m_remoteLastTick.clear();
    m_interpolator.Clear();
    m_lastServerTick = 0;
    m_lastServerTime = 0.0;
}

} // namespace vipterra
