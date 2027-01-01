#pragma once
// ==============================================================================
// VIPTERRA 测试公共辅助
// 说明：GitHub Actions 等托管 CI 机器没有 GPU / Vulkan 驱动，
//       依赖真实 Vulkan 设备的用例应"跳过"而不是"失败"。
//       注意各平台失败方式不同：Windows/Linux 上 vkCreateInstance 失败返回 false，
//       macOS 上找不到 libvulkan.dylib 时 Initialize 直接抛出 std::runtime_error。
// ==============================================================================

#include <doctest/doctest.h>

#include <exception>
#include <string>

#include "vipterra/rhi/VulkanContext.h"

namespace vipterra::test {

// 探测当前环境是否存在可用的 Vulkan 设备（结果进程内缓存，只探测一次）
inline bool HasVulkanDevice() {
    static const bool available = [] {
        VulkanContext probe;
        VulkanContextConfig cfg;
        cfg.headless = true;
        cfg.enableValidation = false;
        try {
            return probe.Initialize(nullptr, cfg);
        } catch (const std::exception&) {
            return false;
        }
    }();
    return available;
}

} // namespace vipterra::test

// 用于替换测试中的 REQUIRE(xxx.Initialize(...))：
// 初始化成功则继续；失败或抛异常（典型为 CI 无 GPU）时给出警告并跳过当前用例剩余断言。
#define VIPTERRA_REQUIRE_VULKAN(initExpr)                                                 \
    do {                                                                                  \
        bool vipterra_vk_ok = false;                                                      \
        std::string vipterra_vk_err;                                                      \
        try {                                                                             \
            vipterra_vk_ok = (initExpr);                                                  \
        } catch (const std::exception& vipterra_vk_ex) {                                  \
            vipterra_vk_err = vipterra_vk_ex.what();                                      \
        }                                                                                 \
        if (!vipterra_vk_ok) {                                                            \
            std::string vipterra_vk_msg =                                                  \
                std::string("当前环境无可用 Vulkan 设备（CI 无 GPU），跳过本用例: ") +       \
                #initExpr;                                                                 \
            if (!vipterra_vk_err.empty()) vipterra_vk_msg += " | " + vipterra_vk_err;      \
            MESSAGE(vipterra_vk_msg);                                                      \
            return;                                                                       \
        }                                                                                 \
    } while (false)
