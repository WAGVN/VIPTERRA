#pragma once
/**
 * @file Entity.h
 * @brief 轻量级实体句柄（Index + Generation）
 * @details 采用 32 位索引 + 32 位代数编码为 64 位句柄，彻底避免实体销毁复用引发的悬垂引用问题
 */

#include <cstdint>
#include <functional>

namespace vipterra {

struct Entity {
    std::uint32_t index = kInvalidIndex;
    std::uint32_t generation = 0;

    static constexpr std::uint32_t kInvalidIndex = 0xFFFFFFFFu;

    constexpr bool IsNull() const noexcept { return index == kInvalidIndex; }
    constexpr explicit operator bool() const noexcept { return !IsNull(); }

    /// 编码为 64 位整数（适合序列化调试与 Lua 绑定）
    constexpr std::uint64_t Pack() const noexcept {
        return (static_cast<std::uint64_t>(generation) << 32) | static_cast<std::uint64_t>(index);
    }

    static constexpr Entity Unpack(std::uint64_t packed) noexcept {
        return Entity{
            static_cast<std::uint32_t>(packed & 0xFFFFFFFFu),
            static_cast<std::uint32_t>(packed >> 32)
        };
    }

    constexpr bool operator==(const Entity& rhs) const noexcept {
        return index == rhs.index && generation == rhs.generation;
    }

    constexpr bool operator!=(const Entity& rhs) const noexcept {
        return !(*this == rhs);
    }

    static constexpr Entity Null() noexcept { return Entity{}; }
};

} // namespace vipterra

namespace std {
template <>
struct hash<vipterra::Entity> {
    std::size_t operator()(const vipterra::Entity& e) const noexcept {
        return std::hash<std::uint64_t>{}(e.Pack());
    }
};
} // namespace std
