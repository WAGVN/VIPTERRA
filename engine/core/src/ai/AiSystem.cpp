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
    while (m_cursor < m_children.size()) {
        const BtStatus st = m_children[m_cursor]->Tick(world, self, bb, deltaTime);
        if (st == BtStatus::Running) return BtStatus::Running;
        if (st == BtStatus::Failure) {
            m_cursor = 0;
            return BtStatus::Failure;
        }
        ++m_cursor;
    }
    m_cursor = 0;
    return BtStatus::Success;
}

void BtSequence::Reset() {
    m_cursor = 0;
    for (auto& c : m_children) c->Reset();
}

BtStatus BtSelector::Tick(World& world, Entity self, Blackboard& bb, float deltaTime) {
    while (m_cursor < m_children.size()) {
        const BtStatus st = m_children[m_cursor]->Tick(world, self, bb, deltaTime);
        if (st == BtStatus::Running) return BtStatus::Running;
        if (st == BtStatus::Success) {
            m_cursor = 0;
            return BtStatus::Success;
        }
        ++m_cursor;
    }
    m_cursor = 0;
    return BtStatus::Failure;
}

void BtSelector::Reset() {
    m_cursor = 0;
    for (auto& c : m_children) c->Reset();
}

BtStatus BtInverter::Tick(World& world, Entity self, Blackboard& bb, float deltaTime) {
    if (!m_child) return BtStatus::Failure;
    const BtStatus st = m_child->Tick(world, self, bb, deltaTime);
    if (st == BtStatus::Success) return BtStatus::Failure;
    if (st == BtStatus::Failure) return BtStatus::Success;
    return BtStatus::Running;
}

BtStatus BtCooldown::Tick(World& world, Entity self, Blackboard& bb, float deltaTime) {
    if (m_remaining > 0.0f) {
        m_remaining = std::max(0.0f, m_remaining - deltaTime);
        return BtStatus::Failure;
    }
    if (!m_child) return BtStatus::Failure;
    const BtStatus st = m_child->Tick(world, self, bb, deltaTime);
    if (st != BtStatus::Failure) {
        m_remaining = m_cooldownSec;
    }
    return st;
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
    m_agents[entity.Pack()].root = std::move(root);
}

void AiSystem::DetachBehaviorTree(Entity entity) {
    m_agents.erase(entity.Pack());
}

Blackboard& AiSystem::GetBlackboard(Entity entity) {
    return m_agents[entity.Pack()].blackboard;
}

void AiSystem::Update(World& world, float deltaTime, float timeOfDay01) {
    for (auto it = m_agents.begin(); it != m_agents.end();) {
        if (!world.IsAlive(Entity::Unpack(it->first))) it = m_agents.erase(it);
        else ++it;
    }

    const auto allTargets = world.View<TransformComponent, TagComponent>();
    for (Entity e : world.View<TransformComponent, AiPerceptionComponent>()) {
        const auto* tf = world.GetComponent<TransformComponent>(e);
        auto* ai = world.GetComponent<AiPerceptionComponent>(e);
        const auto* selfTag = world.GetComponent<TagComponent>(e);
        if (selfTag && !selfTag->active) continue;

        if (!ai->hasHome) {
            ai->homePosition = tf->position;
            ai->hasHome = true;
        }
        ai->outOfLeash = (glm::distance(tf->position, ai->homePosition) > ai->leashDistance);
        if (ai->outOfLeash) {
            ai->threatTable.clear();
            ai->primaryTarget = Entity::Null();
        }

        if (!ai->activeScheduleRole.empty()) {
            ai->currentScheduleActivity = QueryScheduleActivity(ai->activeScheduleRole, timeOfDay01);
        }

        // 视锥感知目标实体
        ai->visibleEntities.clear();
        const Vec3 myPos = tf->GetWorldPosition();
        const Vec3 myFwd = tf->GetForward();
        const float cosHalfFov = std::cos(glm::radians(std::clamp(ai->sightFovDeg * 0.5f, 1.0f, 180.0f)));
        const float rangeSq = ai->sightRange * ai->sightRange;

        for (Entity cand : allTargets) {
            if (cand == e) continue;
            const auto* cTag = world.GetComponent<TagComponent>(cand);
            if (!cTag || !cTag->active) continue;
            if (!ai->targetTag.empty() && cTag->tag != ai->targetTag) continue;

            const Vec3 cPos = world.GetComponent<TransformComponent>(cand)->GetWorldPosition();
            const Vec3 toCand = cPos - myPos;
            const float d2 = glm::length2(toCand);
            if (d2 > rangeSq) continue;
            const float d = std::sqrt(d2);
            const bool inSight = (d < 0.1f) || (glm::dot(toCand / d, myFwd) >= cosHalfFov);
            if (inSight) {
                ai->visibleEntities.push_back(cand);
                if (!ai->outOfLeash && ai->threatTable.find(cand.Pack()) == ai->threatTable.end()) {
                    ai->AddThreat(cand, 10.0f);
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

    // 推进全部挂接了行为树的实体
    std::vector<std::uint64_t> keys;
    keys.reserve(m_agents.size());
    for (const auto& kv : m_agents) keys.push_back(kv.first);

    for (std::uint64_t packed : keys) {
        const Entity e = Entity::Unpack(packed);
        if (!world.IsAlive(e)) continue;
        auto it = m_agents.find(packed);
        if (it == m_agents.end() || !it->second.root) continue;
        it->second.root->Tick(world, e, it->second.blackboard, deltaTime);
    }
}

void AiSystem::Clear() {
    m_agents.clear();
    m_schedules.clear();
}

} // namespace vipterra
