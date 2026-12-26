/**
 * @file AiSystem.cpp
 * @brief 模块化 AI 行为树、黑板、视听感知、仇恨表与日程系统实现
 */

#include "vipterra/ai/AiSystem.h"
#include "vipterra/ecs/TransformSystem.h"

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

void AiSystem::RegisterSchedule(const std::string& role, std::vector<AiScheduleEntry> entries) {
    m_schedules[role] = std::move(entries);
}

std::string AiSystem::QueryScheduleActivity(const std::string& role, float timeOfDay01) const {
    auto it = m_schedules.find(role);
    if (it == m_schedules.end()) return {};
    const float t = timeOfDay01 - std::floor(timeOfDay01);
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
    for (auto& kv : m_agents) {
        kv.second.blackboard.ShiftOrigin(shiftDelta);
    }
}

void AiSystem::Update(World& world, float deltaTime, float timeOfDay01) {
    for (auto it = m_agents.begin(); it != m_agents.end();) {
        if (!world.IsAlive(Entity::Unpack(it->first))) it = m_agents.erase(it);
        else ++it;
    }

    const auto* percPool = world.GetPool<AiPerceptionComponent>();
    const bool hasPerception = (percPool && percPool->Size() > 0);
    if (!hasPerception && m_agents.empty()) {
        return;
    }

    if (hasPerception) {
        struct TargetEntry {
            Entity e = Entity::Null();
            Vec3 pos{0.0f};
        };
        struct TagBucket {
            std::vector<TargetEntry> list;
            bool hasGrid = false;
            std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> grid;
        };
        constexpr float kGridCellSize = 32.0f;
        auto packCell = [](int gx, int gz) noexcept -> std::uint64_t {
            return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(gx)) << 32)
                 | static_cast<std::uint32_t>(gz);
        };

        std::unordered_map<std::string, TagBucket> buckets;
        std::vector<TargetEntry> allBucket;
        bool targetIndexBuilt = false;

        auto ensureTargetIndex = [&]() {
            if (targetIndexBuilt) return;
            targetIndexBuilt = true;
            for (Entity cand : world.View<TransformComponent, TagComponent>()) {
                const auto* cTag = world.GetComponent<TagComponent>(cand);
                if (!cTag || !cTag->active) continue;
                const Vec3 cPos = world.GetComponent<TransformComponent>(cand)->GetWorldPosition();
                TargetEntry entry{cand, cPos};
                allBucket.push_back(entry);
                if (!cTag->tag.empty()) {
                    buckets[cTag->tag].list.push_back(entry);
                }
            }
            for (auto& kv : buckets) {
                if (kv.second.list.size() > 16) {
                    kv.second.hasGrid = true;
                    for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(kv.second.list.size()); ++i) {
                        const Vec3& p = kv.second.list[i].pos;
                        const int gx = static_cast<int>(std::floor(p.x / kGridCellSize));
                        const int gz = static_cast<int>(std::floor(p.z / kGridCellSize));
                        kv.second.grid[packCell(gx, gz)].push_back(i);
                    }
                }
            }
        };

        for (Entity e : world.View<TransformComponent, AiPerceptionComponent>()) {
            const auto* tf = world.GetComponent<TransformComponent>(e);
            auto* ai = world.GetComponent<AiPerceptionComponent>(e);
            const auto* selfTag = world.GetComponent<TagComponent>(e);
            if (selfTag && !selfTag->active) continue;

            if (!ai->hasHome) {
                ai->homePosition = tf->position;
                ai->hasHome = true;
            }
            ai->outOfLeash = (glm::length2(tf->position - ai->homePosition) > (ai->leashDistance * ai->leashDistance));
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
                ensureTargetIndex();
                ai->visibleEntities.clear();
                const Vec3 myPos = tf->GetWorldPosition();
                const Vec3 myFwd = tf->GetForward();
                const float cosHalfFov = std::cos(glm::radians(std::clamp(ai->sightFovDeg * 0.5f, 1.0f, 180.0f)));
                const float cosSq = cosHalfFov * cosHalfFov;
                const float rangeSq = ai->sightRange * ai->sightRange;

                auto evalCandidate = [&](const TargetEntry& cand) {
                    if (cand.e == e) return;
                    const Vec3 toCand = cand.pos - myPos;
                    const float d2 = glm::length2(toCand);
                    if (d2 > rangeSq) return;

                    bool inSight = false;
                    if (d2 < 0.01f) {
                        inSight = true;
                    } else {
                        // 无 sqrt 视锥内判断（假定 myFwd 为单位向量）
                        const float dotFwd = glm::dot(toCand, myFwd);
                        if (cosHalfFov >= 0.0f) {
                            inSight = (dotFwd >= 0.0f) && (dotFwd * dotFwd >= cosSq * d2);
                        } else {
                            inSight = (dotFwd >= 0.0f) || (dotFwd * dotFwd <= cosSq * d2);
                        }
                    }

                    if (inSight) {
                        ai->visibleEntities.push_back(cand.e);
                        if (!ai->outOfLeash && ai->threatTable.find(cand.e.Pack()) == ai->threatTable.end()) {
                            ai->AddThreat(cand.e, 10.0f);
                        }
                    }
                };

                if (ai->targetTag.empty()) {
                    for (const TargetEntry& cand : allBucket) {
                        evalCandidate(cand);
                    }
                } else if (auto bIt = buckets.find(ai->targetTag); bIt != buckets.end()) {
                    const TagBucket& bucket = bIt->second;
                    if (!bucket.hasGrid) {
                        for (const TargetEntry& cand : bucket.list) {
                            evalCandidate(cand);
                        }
                    } else {
                        const int minGx = static_cast<int>(std::floor((myPos.x - ai->sightRange) / kGridCellSize));
                        const int maxGx = static_cast<int>(std::floor((myPos.x + ai->sightRange) / kGridCellSize));
                        const int minGz = static_cast<int>(std::floor((myPos.z - ai->sightRange) / kGridCellSize));
                        const int maxGz = static_cast<int>(std::floor((myPos.z + ai->sightRange) / kGridCellSize));
                        for (int gz = minGz; gz <= maxGz; ++gz) {
                            for (int gx = minGx; gx <= maxGx; ++gx) {
                                if (auto cIt = bucket.grid.find(packCell(gx, gz)); cIt != bucket.grid.end()) {
                                    for (std::uint32_t idx : cIt->second) {
                                        evalCandidate(bucket.list[idx]);
                                    }
                                }
                            }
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
        }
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
}

void AiSystem::Clear() {
    m_agents.clear();
    m_schedules.clear();
    m_agentKeyScratch.clear();
}

} // namespace vipterra
