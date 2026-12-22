#pragma once
// ==============================================================================
// VIPTERRA 测试公共辅助
// 说明：GitHub Actions 等托管 CI 机器没有 GPU / Vulkan 驱动，
//       依赖真实 Vulkan 设备的用例应"跳过"而不是"失败"。
// ==============================================================================

#include <doctest/doctest.h>

#include "vipterra/rhi/VulkanContext.h"

namespace vipterra::test {

// 探测当前环境是否存在可用的 Vulkan 设备（结果进程内缓存，只探测一次）
inline bool HasVulkanDevice() {
    static const bool available = [] {
        VulkanContext probe;
        VulkanContextConfig cfg;
        cfg.headless = true;
        cfg.enableValidation = false;
        return probe.Initialize(nullptr, cfg);
    }();
    return available;
}

} // namespace vipterra::test

// 用于替换测试中的 REQUIRE(xxx.Initialize(...))：
// 初始化成功则继续；失败（典型为 CI 无 GPU）时给出警告并跳过当前用例剩余断言。
#define VIPTERRA_REQUIRE_VULKAN(initExpr)                                                 \
    do {                                                                                  \
        if (!(initExpr)) {                                                                \
            WARN("当前环境无可用 Vulkan 设备（CI 无 GPU），跳过本用例: " #initExpr);       \
            return;                                                                       \
        }                                                                                 \
    } while (false)
