#pragma once
/**
 * @file Types.h
 * @brief 核心基础类型与数学别名定义
 * @details 统一引擎内部使用的整型、句柄与 GLM 类型别名，降低跨模块耦合
 */

#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>
#include <memory>
#include <functional>
#include <optional>
#include <unordered_map>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtx/quaternion.hpp>
#include <glm/gtx/matrix_decompose.hpp>

namespace vipterra {

using i8  = std::int8_t;
using i16 = std::int16_t;
using i32 = std::int32_t;
using i64 = std::int64_t;
using u8  = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using f32 = float;
using f64 = double;

using Vec2  = glm::vec2;
using Vec3  = glm::vec3;
using Vec4  = glm::vec4;
using IVec2 = glm::ivec2;
using IVec3 = glm::ivec3;
using UVec4 = glm::uvec4;
using Mat3  = glm::mat3;
using Mat4  = glm::mat4;
using Quat  = glm::quat;

/// 通用结果返回结构，适合跨层接口返回错误原因而非依赖异常
struct Result {
    bool ok = true;
    std::string message;

    static Result Ok() { return {true, {}}; }
    static Result Fail(std::string msg) { return {false, std::move(msg)}; }
    explicit operator bool() const noexcept { return ok; }
};

/// 轴对齐包围盒（AABB），用于视锥裁剪、阴影贴图自适应与模型尺寸统计
struct AABB {
    Vec3 min{0.0f};
    Vec3 max{0.0f};
    bool valid = false;

    void Expand(const Vec3& p) noexcept {
        if (!valid) {
            min = max = p;
            valid = true;
            return;
        }
        min = glm::min(min, p);
        max = glm::max(max, p);
    }

    void Expand(const AABB& other) noexcept {
        if (!other.valid) return;
        Expand(other.min);
        Expand(other.max);
    }

    Vec3 Center() const noexcept { return (min + max) * 0.5f; }
    Vec3 Extents() const noexcept { return (max - min) * 0.5f; }
};

} // namespace vipterra
