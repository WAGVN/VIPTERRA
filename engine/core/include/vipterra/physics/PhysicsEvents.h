#pragma once
/**
 * @file PhysicsEvents.h
 * @brief 物理碰撞事件、触发器事件与射线查询结果定义
 */

#include "vipterra/core/Types.h"
#include "vipterra/ecs/Entity.h"

namespace vipterra {

enum class PhysicsEventType : std::uint8_t {
    CollisionEnter = 0,
    CollisionExit  = 1,
    TriggerEnter   = 2,
    TriggerExit    = 3
};

struct PhysicsContactEvent {
    PhysicsEventType type = PhysicsEventType::CollisionEnter;
    Entity entityA = Entity::Null();
    Entity entityB = Entity::Null();
    Vec3 contactPoint{0.0f};
    Vec3 contactNormal{0.0f, 1.0f, 0.0f};
};

struct RaycastHit {
    bool hit = false;
    Entity entity = Entity::Null();
    Vec3 point{0.0f};
    Vec3 normal{0.0f, 1.0f, 0.0f};
    float distance = 0.0f;
    std::string hitboxTag;
    std::uint16_t collisionLayer = 0;
};

} // namespace vipterra
