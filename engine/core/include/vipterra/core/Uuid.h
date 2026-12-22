#pragma once
/**
 * @file Uuid.h
 * @brief 64 位唯一标识符生成器
 * @details 用于场景序列化与预制体实例化时保持跨运行期稳定的实体与父子引用关系
 */

#include <cstdint>
#include <string>

namespace vipterra {

class Uuid {
public:
    Uuid() = default;
    explicit Uuid(std::uint64_t value) noexcept : m_value(value) {}

    /// 生成一个新的随机非零 64 位 UUID
    static Uuid Generate();

    /// 从十六进制字符串解析
    static Uuid FromHexString(const std::string& hex);

    std::uint64_t Value() const noexcept { return m_value; }
    bool IsValid() const noexcept { return m_value != 0; }
    std::string ToHexString() const;

    bool operator==(const Uuid& rhs) const noexcept { return m_value == rhs.m_value; }
    bool operator!=(const Uuid& rhs) const noexcept { return m_value != rhs.m_value; }

private:
    std::uint64_t m_value = 0;
};

} // namespace vipterra

namespace std {
template <>
struct hash<vipterra::Uuid> {
    std::size_t operator()(const vipterra::Uuid& id) const noexcept {
        return std::hash<std::uint64_t>{}(id.Value());
    }
};
} // namespace std
