/**
 * @file AiSystem.cpp
 * @brief 模块化 AI 行为树、黑板、视听感知、仇恨表与日程系统实现
 */

#include "vipterra/ai/AiSystem.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/physics/PhysicsWorld.h"

#include <algorithm>
#include <cmath>

namespace vipterra {

BtStatus BtSequence::Tick(World& world, Entity self, Blackboard& bb, float deltaTime) {
    std::size_t cursor = bb.GetBtState().GetOrCreate(this).cursor;
    while (cursor < m_children.size()) {
        const BtStatus st = m_children[cursor]->Tick(world, self, bb, deltaTime);
        if (st == BtStatus::Running) {
            bb.GetBtState().GetOrCreate(this).cursor = cursor;
            return BtStatus::Running;
        }
        if (st == BtStatus::Failure) {
            bb.GetBtState().GetOrCreate(this).cursor = 0;
            return BtStatus::Failure;
        }
        ++cursor;
    }
    bb.GetBtState().GetOrCreate(this).cursor = 0;
    return BtStatus::Success;
}

void BtSequence::Reset(Blackboard& bb) const {
    bb.GetBtState().ResetNode(this);
    for (const auto& c : m_children) {
        if (c) c->Reset(bb);
    }
}

BtStatus BtSelector::Tick(World& world, Entity self, Blackboard& bb, float deltaTime) {
    std::size_t cursor = bb.GetBtState().GetOrCreate(this).cursor;
    while (cursor < m_children.size()) {
        const BtStatus st = m_children[cursor]->Tick(world, self, bb, deltaTime);
        if (st == BtStatus::Running) {
            bb.GetBtState().GetOrCreate(this).cursor = cursor;
            return BtStatus::Running;
        }
        if (st == BtStatus::Success) {
            bb.GetBtState().GetOrCreate(this).cursor = 0;
            return BtStatus::Success;
        }
        ++cursor;
    }
    bb.GetBtState().GetOrCreate(this).cursor = 0;
    return BtStatus::Failure;
}

void BtSelector::Reset(Blackboard& bb) const {
    bb.GetBtState().ResetNode(this);
    for (const auto& c : m_children) {
        if (c) c->Reset(bb);
    }
}

BtStatus BtInverter::Tick(World& world, Entity self, Blackboard& bb, float deltaTime) {
    if (!m_child) return BtStatus::Failure;
    const BtStatus st = m_child->Tick(world, self, bb, deltaTime);
    if (st == BtStatus::Success) return BtStatus::Failure;
    if (st == BtStatus::Failure) return BtStatus::Success;
    return BtStatus::Running;
}

void BtInverter::Reset(Blackboard& bb) const {
    if (m_child) m_child->Reset(bb);
}

BtStatus BtCooldown::Tick(World& world, Entity self, Blackboard& bb, float deltaTime) {
    auto& state = bb.GetBtState();
    auto& mem = state.GetOrCreate(this);
    if (state.drivenByAiSystem) {
        if (mem.readyAtTime > 0.0 && state.elapsedTime < mem.readyAtTime) {
            return BtStatus::Failure;
        }
    } else if (mem.fallbackRemaining > 0.0f) {
        mem.fallbackRemaining = std::max(0.0f, mem.fallbackRemaining - deltaTime);
        return BtStatus::Failure;
    }

    if (!m_child) return BtStatus::Failure;
    const BtStatus st = m_child->Tick(world, self, bb, deltaTime);
    if (st == BtStatus::Success) {
        auto& mAfter = bb.GetBtState().GetOrCreate(this);
        if (bb.GetBtState().drivenByAiSystem) {
            mAfter.readyAtTime = bb.GetBtState().elapsedTime + static_cast<double>(m_cooldownSec);
        } else {
            mAfter.fallbackRemaining = m_cooldownSec;
        }
    }
    return st;
}

void BtCooldown::Reset(Blackboard& bb) const {
    bb.GetBtState().ResetNode(this);
    if (m_child) m_child->Reset(bb);
}

BtStatus BtParallel::Tick(World& world, Entity self, Blackboard& bb, float deltaTime) {
    if (m_children.empty()) return BtStatus::Success;
    std::size_t successCount = 0;
    std::size_t failureCount = 0;
    for (const auto& c : m_children) {
        if (!c) { ++successCount; continue; }
        const BtStatus st = c->Tick(world, self, bb, deltaTime);
        if (st == BtStatus::Success) ++successCount;
        else if (st == BtStatus::Failure) ++failureCount;
    }
    if (m_policy == Policy::RequireOne) {
        if (successCount > 0) {
            for (const auto& c : m_children) {
                if (c) c->Reset(bb);
            }
            return BtStatus::Success;
        }
        if (failureCount == m_children.size()) return BtStatus::Failure;
        return BtStatus::Running;
    }
    if (failureCount > 0) {
        for (const auto& c : m_children) {
            if (c) c->Reset(bb);
        }
        return BtStatus::Failure;
    }
    if (successCount == m_children.size()) return BtStatus::Success;
    return BtStatus::Running;
}

void BtParallel::Reset(Blackboard& bb) const {
    bb.GetBtState().ResetNode(this);
    for (const auto& c : m_children) {
        if (c) c->Reset(bb);
    }
}

BtStatus BtRepeater::Tick(World& world, Entity self, Blackboard& bb, float deltaTime) {
    if (!m_child) return BtStatus::Failure;
    (void)bb.GetBtState().GetOrCreate(this);
    const BtStatus st = m_child->Tick(world, self, bb, deltaTime);
    auto& mem = bb.GetBtState().GetOrCreate(this);
    if (st == BtStatus::Failure) {
        mem.counter = 0;
        return BtStatus::Failure;
    }
    if (st == BtStatus::Success) {
        ++mem.counter;
        if (m_repeatCount > 0 && mem.counter >= m_repeatCount) {
            mem.counter = 0;
            return BtStatus::Success;
        }
        return BtStatus::Running;
    }
    return BtStatus::Running;
}

void BtRepeater::Reset(Blackboard& bb) const {
    bb.GetBtState().ResetNode(this);
    if (m_child) m_child->Reset(bb);
}

BtStatus BtTimeout::Tick(World& world, Entity self, Blackboard& bb, float deltaTime) {
    if (!m_child) return BtStatus::Failure;
    float elapsed = bb.GetBtState().GetOrCreate(this).timer + std::max(0.0f, deltaTime);
    if (elapsed > m_timeoutSec) {
        bb.GetBtState().GetOrCreate(this).timer = 0.0f;
        m_child->Reset(bb);
        return BtStatus::Failure;
    }
    bb.GetBtState().GetOrCreate(this).timer = elapsed;
    const BtStatus st = m_child->Tick(world, self, bb, deltaTime);
    if (st != BtStatus::Running) {
        bb.GetBtState().GetOrCreate(this).timer = 0.0f;
    }
    return st;
}

void BtTimeout::Reset(Blackboard& bb) const {
    bb.GetBtState().ResetNode(this);
    if (m_child) m_child->Reset(bb);
}

void AiSystem::EmitSoundStimulus(const Vec3& worldPos, float radius, Entity source) {
    m_soundStimuli.push_back(SoundStimulus{worldPos, std::max(0.1f, radius), source});
}

void AiSystem::RegisterSchedule(const std::string& role, std::vector<AiScheduleEntry> entries) {
    m_schedules[role] = std::move(entries);
}

void AiSystem::AppendScheduleEntry(const std::string& role, AiScheduleEntry entry) {
    m_schedules[role].push_back(std::move(entry));
}

std::string AiSystem::QueryScheduleActivity(const std::string& role, float timeOfDay01) const {
    auto it = m_schedules.find(role);
    if (it == m_schedules.end()) return {};
    if (!std::isfinite(timeOfDay01)) return {};
    float t = std::fmod(timeOfDay01, 1.0f);
    if (t < 0.0f) t += 1.0f;
    for (const auto& e : it->second) {
        if (e.startTime01 <= e.endTime01) {
            if (t >= e.startTime01 && t < e.endTime01) return e.activity;
        } else {
            if (t >= e.startTime01 || t < e.endTime01) return e.activity;
        }
    }
    return {};
}

void AiSystem::AttachBehaviorTree(Entity entity, std::shared_ptr<BtNode> root) {
    if (entity.IsNull()) return;
    auto& rt = m_agents[entity.Pack()];
    rt.blackboard.GetBtState().Clear();
    rt.root = std::move(root);
}

void AiSystem::DetachBehaviorTree(Entity entity) {
    m_agents.erase(entity.Pack());
}

Blackboard& AiSystem::GetBlackboard(Entity entity) {
    return m_agents[entity.Pack()].blackboard;
}

void AiSystem::ShiftOrigin(World& world, const Vec3& shiftDelta) {
    if (glm::length2(shiftDelta) < 1e-8f) return;
    if (auto* pool = world.GetPool<AiPerceptionComponent>()) {
        for (auto& ai : pool->Data()) {
            if (ai.hasHome) ai.homePosition -= shiftDelta;
        }
    }
    for (auto& s : m_soundStimuli) {
        s.pos -= shiftDelta;
    }
    for (auto& kv : m_agents) {
        kv.second.blackboard.ShiftOrigin(shiftDelta);
    }
    m_spatialEntries.clear();
    m_spatialCells.clear();
}

void AiSystem::Update(World& world, float deltaTime, float timeOfDay01, const PhysicsWorld* physics) {
    for (auto it = m_agents.begin(); it != m_agents.end();) {
        if (!world.IsAlive(Entity::Unpack(it->first))) it = m_agents.erase(it);
        else ++it;
    }

    const auto* percPool = world.GetPool<AiPerceptionComponent>();
    const bool hasPerception = (percPool && percPool->Size() > 0);
    if (!hasPerception && m_agents.empty()) {
        m_soundStimuli.clear();
        return;
    }

    if (hasPerception) {
        constexpr float kGridCellSize = 32.0f;
        auto packCell = [](int gx, int gz) noexcept -> std::uint64_t {
            return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(gx)) << 32)
                 | static_cast<std::uint32_t>(gz);
        };

        // 增量更新持久化空间哈希网格（仅在实体迁移网格或新增/销毁时调整桶）
        bool spatialUpdated = false;
        auto ensureSpatialIndex = [&]() {
            if (spatialUpdated) return;
            spatialUpdated = true;
            for (auto it = m_spatialEntries.begin(); it != m_spatialEntries.end(); ) {
                const Entity e = it->second.entity;
                const auto* tag = world.GetComponent<TagComponent>(e);
                const auto* eTf = world.GetComponent<TransformComponent>(e);
                if (!world.IsAlive(e) || !tag || !tag->active || !eTf) {
                    const std::uint64_t oldCellKey = it->second.cellKey;
                    if (auto cIt = m_spatialCells.find(oldCellKey); cIt != m_spatialCells.end()) {
                        cIt->second.erase(std::remove(cIt->second.begin(), cIt->second.end(), it->first), cIt->second.end());
                        if (cIt->second.empty()) m_spatialCells.erase(cIt);
                    }
                    it = m_spatialEntries.erase(it);
                } else {
                    ++it;
                }
            }
            world.ForEach<TransformComponent, TagComponent>([&](Entity cand, TransformComponent& tf, TagComponent& cTag) {
                if (!cTag.active) return;
                const Vec3 cPos = tf.dirty
                    ? Vec3(TransformSystem::ComputeWorldMatrix(world, cand)[3])
                    : tf.GetWorldPosition();
                const int gx = static_cast<int>(std::floor(cPos.x / kGridCellSize));
                const int gz = static_cast<int>(std::floor(cPos.z / kGridCellSize));
                const std::uint64_t ck = packCell(gx, gz);
                const std::uint64_t pk = cand.Pack();
                auto it = m_spatialEntries.find(pk);
                if (it == m_spatialEntries.end()) {
                    m_spatialEntries[pk] = SpatialEntry{cand, cPos, cTag.tag, ck};
                    m_spatialCells[ck].push_back(pk);
                } else {
                    it->second.pos = cPos;
                    it->second.tag = cTag.tag;
                    if (it->second.cellKey != ck) {
                        const std::uint64_t oldCk = it->second.cellKey;
                        if (auto cIt = m_spatialCells.find(oldCk); cIt != m_spatialCells.end()) {
                            cIt->second.erase(std::remove(cIt->second.begin(), cIt->second.end(), pk), cIt->second.end());
                            if (cIt->second.empty()) m_spatialCells.erase(cIt);
                        }
                        it->second.cellKey = ck;
                        m_spatialCells[ck].push_back(pk);
                    }
                }
            });
        };

        world.ForEach<TransformComponent, AiPerceptionComponent>([&](Entity e, TransformComponent& tfComp, AiPerceptionComponent& aiComp) {
            const auto* tf = &tfComp;
            auto* ai = &aiComp;
            const auto* selfTag = world.GetComponent<TagComponent>(e);
            if (selfTag && !selfTag->active) return;

            const Vec3 myPos = tf->dirty
                ? Vec3(TransformSystem::ComputeWorldMatrix(world, e)[3])
                : tf->GetWorldPosition();
            if (!ai->hasHome) {
                ai->homePosition = myPos;
                ai->hasHome = true;
            }
            ai->outOfLeash = (glm::length2(myPos - ai->homePosition) > (ai->leashDistance * ai->leashDistance));
            if (ai->outOfLeash) {
                ai->threatTable.clear();
                ai->primaryTarget = Entity::Null();
            }

            if (!ai->activeScheduleRole.empty()) {
                ai->currentScheduleActivity = QueryScheduleActivity(ai->activeScheduleRole, timeOfDay01);
            }

            // 可选感知节流，降低大规模 NPC 同帧视锥计算成本
            bool doPerceptionScan = true;
            if (ai->perceptionInterval > 0.0f) {
                ai->perceptionAccum += std::max(0.0f, deltaTime);
                if (ai->perceptionAccum >= ai->perceptionInterval) {
                    ai->perceptionAccum = std::fmod(ai->perceptionAccum, ai->perceptionInterval);
                } else {
                    doPerceptionScan = false;
                }
            }

            if (doPerceptionScan) {
                ensureSpatialIndex();
                ai->visibleEntities.clear();
                const Vec3 myFwd = tf->GetForward();
                const float cosHalfFov = std::cos(glm::radians(std::clamp(ai->sightFovDeg * 0.5f, 1.0f, 180.0f)));
                const float cosSq = cosHalfFov * cosHalfFov;
                const float rangeSq = ai->sightRange * ai->sightRange;

                auto evalCandidate = [&](const SpatialEntry& cand) {
                    if (cand.entity == e) return;
                    if (!ai->targetTag.empty() && cand.tag != ai->targetTag) return;
                    const Vec3 toCand = cand.pos - myPos;
                    const float d2 = glm::length2(toCand);
                    if (d2 > rangeSq) return;

                    bool inSight = false;
                    if (d2 < 0.01f) {
                        inSight = true;
                    } else {
                        const float dotFwd = glm::dot(toCand, myFwd);
                        if (cosHalfFov >= 0.0f) {
                            inSight = (dotFwd >= 0.0f) && (dotFwd * dotFwd >= cosSq * d2);
                        } else {
                            inSight = (dotFwd >= 0.0f) || (dotFwd * dotFwd <= cosSq * d2);
                        }
                    }

                    if (inSight && ai->requireLineOfSight && physics && d2 > 0.04f) {
                        const float dist = std::sqrt(d2);
                        const Vec3 dir = toCand / dist;
                        const RaycastHit losHit = physics->Raycast(
                            myPos + Vec3(0.0f, 1.0f, 0.0f), dir, dist, true, 0xFFFF, e
                        );
                        if (losHit.hit && losHit.entity != cand.entity && losHit.distance < dist - 0.2f) {
                            inSight = false;
                        }
                    }

                    if (inSight) {
                        ai->visibleEntities.push_back(cand.entity);
                        if (!ai->outOfLeash && ai->threatTable.find(cand.entity.Pack()) == ai->threatTable.end()) {
                            ai->AddThreat(cand.entity, 10.0f);
                        }
                    }
                };

                const int minGx = static_cast<int>(std::floor((myPos.x - ai->sightRange) / kGridCellSize));
                const int maxGx = static_cast<int>(std::floor((myPos.x + ai->sightRange) / kGridCellSize));
                const int minGz = static_cast<int>(std::floor((myPos.z - ai->sightRange) / kGridCellSize));
                const int maxGz = static_cast<int>(std::floor((myPos.z + ai->sightRange) / kGridCellSize));
                for (int gz = minGz; gz <= maxGz; ++gz) {
                    for (int gx = minGx; gx <= maxGx; ++gx) {
                        auto cIt = m_spatialCells.find(packCell(gx, gz));
                        if (cIt == m_spatialCells.end()) continue;
                        for (std::uint64_t pk : cIt->second) {
                            if (auto eIt = m_spatialEntries.find(pk); eIt != m_spatialEntries.end()) {
                                evalCandidate(eIt->second);
                            }
                        }
                    }
                }
            } else {
                ai->visibleEntities.erase(
                    std::remove_if(ai->visibleEntities.begin(), ai->visibleEntities.end(),
                        [&](Entity ve) { return !world.IsAlive(ve); }),
                    ai->visibleEntities.end()
                );
            }

            // 声音刺激事件感知
            if (!m_soundStimuli.empty() && ai->hearingRange > 0.01f) {
                for (const auto& stim : m_soundStimuli) {
                    if (stim.source == e) continue;
                    const float effRadius = std::min(ai->hearingRange, stim.radius);
                    if (glm::length2(stim.pos - myPos) <= effRadius * effRadius) {
                        if (!stim.source.IsNull() && !ai->outOfLeash) {
                            ai->AddThreat(stim.source, 5.0f);
                        }
                        if (auto aIt = m_agents.find(e.Pack()); aIt != m_agents.end()) {
                            aIt->second.blackboard.Set<Vec3>("lastHeardPos", stim.pos);
                        }
                    }
                }
            }

            // 仇恨衰减并剔除死亡目标
            for (auto it = ai->threatTable.begin(); it != ai->threatTable.end();) {
                const Entity te = Entity::Unpack(it->first);
                it->second -= deltaTime * 1.5f;
                if (!world.IsAlive(te) || it->second <= 0.0f) it = ai->threatTable.erase(it);
                else ++it;
            }
            ai->primaryTarget = ai->GetHighestThreatTarget(world);
        });
    }

    // 推进全部挂接了行为树的实体（复用成员变量切片缓冲，消除每帧容器分配）
    m_agentKeyScratch.clear();
    m_agentKeyScratch.reserve(m_agents.size());
    for (const auto& kv : m_agents) m_agentKeyScratch.push_back(kv.first);

    for (std::uint64_t packed : m_agentKeyScratch) {
        const Entity e = Entity::Unpack(packed);
        if (!world.IsAlive(e)) continue;
        auto it = m_agents.find(packed);
        if (it == m_agents.end() || !it->second.root) continue;
        auto& btState = it->second.blackboard.GetBtState();
        btState.drivenByAiSystem = true;
        btState.elapsedTime += static_cast<double>(std::max(0.0f, deltaTime));
        it->second.root->Tick(world, e, it->second.blackboard, deltaTime);
    }
    m_soundStimuli.clear();
}

void AiSystem::Clear() {
    m_agents.clear();
    m_schedules.clear();
    m_soundStimuli.clear();
    m_spatialEntries.clear();
    m_spatialCells.clear();
    m_agentKeyScratch.clear();
}

} // namespace vipterra
