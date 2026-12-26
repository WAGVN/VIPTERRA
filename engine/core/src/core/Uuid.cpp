/**
 * @file Uuid.cpp
 * @brief 64 位随机 UUID 生成与零流分配十六进制转换实现
 */

#include "vipterra/core/Uuid.h"

#include <random>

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
    std::size_t i = 0;
    while (i < hex.size() && (hex[i] == ' ' || hex[i] == '\t')) {
        ++i;
    }
    if (i + 1 < hex.size() && hex[i] == '0' && (hex[i + 1] == 'x' || hex[i + 1] == 'X')) {
        i += 2;
    }
    for (; i < hex.size(); ++i) {
        const char ch = hex[i];
        std::uint64_t nibble = 0;
        if (ch >= '0' && ch <= '9') {
            nibble = static_cast<std::uint64_t>(ch - '0');
        } else if (ch >= 'a' && ch <= 'f') {
            nibble = static_cast<std::uint64_t>(ch - 'a' + 10);
        } else if (ch >= 'A' && ch <= 'F') {
            nibble = static_cast<std::uint64_t>(ch - 'A' + 10);
        } else {
            break;
        }
        val = (val << 4) | nibble;
    }
    return Uuid(val);
}

std::string Uuid::ToHexString() const {
    static constexpr char kHexDigits[] = "0123456789abcdef";
    char buf[16];
    std::uint64_t v = m_value;
    for (int i = 15; i >= 0; --i) {
        buf[i] = kHexDigits[v & 0xFu];
        v >>= 4;
    }
    return std::string(buf, 16);
}

} // namespace vipterra
