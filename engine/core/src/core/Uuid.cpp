/**
 * @file Uuid.cpp
 * @brief 64 位随机 UUID 生成与序列化实现
 */

#include "vipterra/core/Uuid.h"

#include <iomanip>
#include <random>
#include <sstream>

namespace vipterra {

Uuid Uuid::Generate() {
    static thread_local std::random_device rd;
    static thread_local std::mt19937_64 engine(
        (static_cast<std::uint64_t>(rd()) << 32) ^ static_cast<std::uint64_t>(rd())
    );
    static thread_local std::uniform_int_distribution<std::uint64_t> dist(1, UINT64_MAX);
    return Uuid(dist(engine));
}

Uuid Uuid::FromHexString(const std::string& hex) {
    if (hex.empty()) return Uuid(0);
    std::uint64_t val = 0;
    std::istringstream iss(hex);
    iss >> std::hex >> val;
    return Uuid(val);
}

std::string Uuid::ToHexString() const {
    std::ostringstream oss;
    oss << std::hex << std::setfill('0') << std::setw(16) << m_value;
    return oss.str();
}

} // namespace vipterra
