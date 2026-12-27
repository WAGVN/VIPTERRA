#pragma once
/**
 * @file VulkanContext.h
 * @brief NVRHI + Vulkan 后端上下文与交换链管理
 * @details
 *  采用全平台零外部 Vulkan SDK 方案：
 *   - 使用 Vulkan-Hpp 动态加载器运行时加载系统 vulkan-1.dll / libvulkan.so / libMoltenVK.dylib；
 *   - 优先选择独立 GPU（Discrete GPU），兼容 macOS Portability 扩展；
 *   - 提供统一的 ZeroVulkanBindingOffsets() 确保 NVRHI 描述符绑定与 GLSL set/binding 1:1 对齐。
 */

#include "vipterra/asset/AssetTypes.h"
#include "vipterra/platform/Window.h"

#include <nvrhi/nvrhi.h>
#include <nvrhi/vulkan.h>

#include <cstdint>
#include <string>
#include <vector>

namespace vipterra {

/// 归零 NVRHI 默认 VulkanBindingOffsets（原默认值 {0, 128, 256, 384}）
/// 铁律：引擎所有 BindingLayoutDesc 必须使用此函数，使 GLSL layout(set=S, binding=B) 零偏移一一对应
constexpr nvrhi::VulkanBindingOffsets ZeroVulkanBindingOffsets() noexcept {
    return nvrhi::VulkanBindingOffsets{}
        .setShaderResourceOffset(0)
        .setSamplerOffset(0)
        .setConstantBufferOffset(0)
        .setUnorderedAccessViewOffset(0);
}

struct VulkanContextConfig {
    bool headless = false;
#ifdef NDEBUG
    bool enableValidation = false;
#else
    bool enableValidation = true;
#endif
    bool vsync = true;
    std::string appName = "VIPTERRA";
};

class VulkanContext {
public:
    static constexpr std::uint32_t kMaxFramesInFlight = 3;

    VulkanContext() = default;
    ~VulkanContext();

    VulkanContext(const VulkanContext&) = delete;
    VulkanContext& operator=(const VulkanContext&) = delete;

    /// 初始化 Vulkan 实例、物理/逻辑设备、NVRHI 设备与可选交换链
    bool Initialize(Window* window, const VulkanContextConfig& config);
    void Shutdown();

    /// 重建交换链（窗口 Resize 或 OutOfDate 时调用）
    bool ResizeSwapChain(std::uint32_t width, std::uint32_t height);

    /// 开始一帧（窗口模式下 AcquireNextImage，Headless 模式下直接返回 true）
    bool BeginFrame(std::uint32_t& outImageIndex);

    /// 在主渲染命令列表提交前挂载交换链 Present 信号量，使渲染与 Present 合并为单次 QueueSubmit
    void QueueSignalPresentSemaphore();

    /// 结束一帧并呈现（presentAlreadySignaled=true 时跳过空同步提交直接 Present）
    bool EndFrame(bool presentAlreadySignaled = false);

    /// 等待 GPU 全部队列执行完毕
    void WaitIdle();

    bool IsInitialized() const noexcept { return m_initialized; }
    bool IsHeadless() const noexcept { return m_headless; }

    nvrhi::IDevice* GetDevice() const noexcept { return m_nvrhiDevice.Get(); }
    nvrhi::vulkan::IDevice* GetVulkanDevice() const noexcept { return m_vkNvrhiDevice.Get(); }

    std::uint32_t GetSwapChainWidth() const noexcept { return m_swapChainWidth; }
    std::uint32_t GetSwapChainHeight() const noexcept { return m_swapChainHeight; }
    nvrhi::Format GetSwapChainFormat() const noexcept { return m_swapChainFormat; }
    std::uint32_t GetSwapChainImageCount() const noexcept { return static_cast<std::uint32_t>(m_swapChainTextures.size()); }
    nvrhi::TextureHandle GetSwapChainTexture(std::uint32_t index) const;
    nvrhi::TextureHandle GetCurrentBackBuffer() const { return GetSwapChainTexture(m_currentImageIndex); }

    const std::string& GetGpuName() const noexcept { return m_gpuName; }
    std::uint32_t GetValidationErrorCount() const noexcept { return m_validationErrorCount; }

    /// 便捷工具：将任意 RGBA8 纹理从 GPU 回读至 CPU 内存（支持离屏测试与截屏）
    bool ReadbackTextureRGBA8(nvrhi::ITexture* texture, ImageDataRGBA8& outImage);

    /// 便捷工具：将任意 RGBA8 纹理直接导出为 PNG 文件
    bool SaveTextureToPng(nvrhi::ITexture* texture, const std::string& path);

private:
    bool CreateInstance(const VulkanContextConfig& config);
    bool CreateSurface(Window* window);
    bool PickPhysicalDevice();
    bool CreateLogicalDevice(const VulkanContextConfig& config);
    bool CreateSwapChain(std::uint32_t width, std::uint32_t height, bool vsync);
    void DestroySwapChain();

    bool m_initialized = false;
    bool m_headless = false;
    bool m_vsync = true;
    std::uint32_t m_validationErrorCount = 0;
    std::string m_gpuName;

    VkInstance m_instance = VK_NULL_HANDLE;
    VkSurfaceKHR m_surface = VK_NULL_HANDLE;
    VkPhysicalDevice m_physicalDevice = VK_NULL_HANDLE;
    VkDevice m_device = VK_NULL_HANDLE;
    VkQueue m_graphicsQueue = VK_NULL_HANDLE;
    std::uint32_t m_graphicsQueueFamily = 0;

    VkSwapchainKHR m_swapChain = VK_NULL_HANDLE;
    VkFormat m_vkSwapChainFormat = VK_FORMAT_B8G8R8A8_UNORM;
    nvrhi::Format m_swapChainFormat = nvrhi::Format::BGRA8_UNORM;
    std::uint32_t m_swapChainWidth = 0;
    std::uint32_t m_swapChainHeight = 0;
    std::uint32_t m_currentImageIndex = 0;

    std::vector<VkImage> m_swapChainImages;
    std::vector<nvrhi::TextureHandle> m_swapChainTextures;

    std::uint32_t m_frameIndex = 0;
    std::vector<const char*> m_enabledInstanceExtensions;
    VkSemaphore m_acquireSemaphores[kMaxFramesInFlight]{};
    // 每张交换链图像对应独立的 present 信号量，避免与未完成呈现的图像冲突引发闪烁抖动
    std::vector<VkSemaphore> m_presentSemaphores;
    nvrhi::EventQueryHandle m_frameQueries[kMaxFramesInFlight];
    bool m_frameQueryPending[kMaxFramesInFlight]{};
    nvrhi::CommandListHandle m_presentSyncCmd;

    nvrhi::vulkan::DeviceHandle m_vkNvrhiDevice;
    nvrhi::DeviceHandle m_nvrhiDevice;
    nvrhi::IMessageCallback* m_messageCallback = nullptr;
};

} // namespace vipterra
