/**
 * @file VulkanContext.cpp
 * @brief NVRHI + Vulkan 后端上下文、动态加载器与交换链实现
 */

// 关键：必须在包含 <vulkan/vulkan.hpp> 之前启用动态分发器，并在本唯一编译单元内提供存储定义
#define VULKAN_HPP_DISPATCH_LOADER_DYNAMIC 1
#include <vulkan/vulkan.hpp>

VULKAN_HPP_DEFAULT_DISPATCH_LOADER_DYNAMIC_STORAGE

#include "vipterra/rhi/VulkanContext.h"
#include "vipterra/asset/HdriLoader.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"

#include <nvrhi/validation.h>

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#include <algorithm>
#include <cstring>
#include <set>

namespace vipterra {

namespace {

/// 将 NVRHI 验证层/设备消息路由至 VIPTERRA 日志系统并统计错误数
class NvrhiLogCallback final : public nvrhi::IMessageCallback {
public:
    explicit NvrhiLogCallback(std::uint32_t* errorCounter) : m_errorCounter(errorCounter) {}

    void message(nvrhi::MessageSeverity severity, const char* messageText) override {
        const char* text = messageText ? messageText : "";
        switch (severity) {
            case nvrhi::MessageSeverity::Info:
                VIPTERRA_LOG_INFO("NVRHI", text);
                break;
            case nvrhi::MessageSeverity::Warning:
                VIPTERRA_LOG_WARN("NVRHI", text);
                break;
            case nvrhi::MessageSeverity::Error:
            case nvrhi::MessageSeverity::Fatal:
                if (m_errorCounter) ++(*m_errorCounter);
                VIPTERRA_LOG_ERROR("NVRHI", text);
                break;
        }
    }

private:
    std::uint32_t* m_errorCounter = nullptr;
};

nvrhi::Format VkFormatToNvrhi(VkFormat format) {
    switch (format) {
        case VK_FORMAT_B8G8R8A8_UNORM: return nvrhi::Format::BGRA8_UNORM;
        case VK_FORMAT_B8G8R8A8_SRGB:  return nvrhi::Format::SBGRA8_UNORM;
        case VK_FORMAT_R8G8B8A8_UNORM: return nvrhi::Format::RGBA8_UNORM;
        case VK_FORMAT_R8G8B8A8_SRGB:  return nvrhi::Format::SRGBA8_UNORM;
        default:                       return nvrhi::Format::BGRA8_UNORM;
    }
}

// 动态分发辅助宏：全平台零外部 Vulkan SDK 依赖，所有 Vulkan API 调用均经由 Vulkan-Hpp 动态分发器转发
#define DVK(fn) VULKAN_HPP_DEFAULT_DISPATCHER.fn

bool HasExtension(const std::vector<VkExtensionProperties>& exts, const char* name) {
    for (const auto& e : exts) {
        if (std::strcmp(e.extensionName, name) == 0) return true;
    }
    return false;
}

bool HasLayer(const std::vector<VkLayerProperties>& layers, const char* name) {
    for (const auto& l : layers) {
        if (std::strcmp(l.layerName, name) == 0) return true;
    }
    return false;
}

} // namespace

VulkanContext::~VulkanContext() {
    Shutdown();
}

bool VulkanContext::Initialize(Window* window, const VulkanContextConfig& config) {
    if (m_initialized) return true;

    m_headless = config.headless || (window == nullptr) || window->IsHeadless();
    m_vsync = config.vsync;
    m_validationErrorCount = 0;

    // 步骤 1：通过 Vulkan-Hpp DynamicLoader 加载系统 Vulkan 驱动入口
    static bool s_loaderReady = false;
    static vk::detail::DynamicLoader s_dynamicLoader;
    if (!s_loaderReady) {
        auto vkGetInstanceProcAddr = s_dynamicLoader.getProcAddress<PFN_vkGetInstanceProcAddr>("vkGetInstanceProcAddr");
        if (!vkGetInstanceProcAddr) {
            VIPTERRA_LOG_ERROR("Vulkan", "Unable to load vkGetInstanceProcAddr from the system driver!");
            return false;
        }
        VULKAN_HPP_DEFAULT_DISPATCHER.init(vkGetInstanceProcAddr);
        s_loaderReady = true;
    }

    if (!CreateInstance(config)) return false;

    // 步骤 2：初始化 Instance 级别函数指针
    VULKAN_HPP_DEFAULT_DISPATCHER.init(vk::Instance(m_instance));

    if (!m_headless && !CreateSurface(window)) {
        Shutdown();
        return false;
    }

    if (!PickPhysicalDevice()) {
        Shutdown();
        return false;
    }

    if (!CreateLogicalDevice(config)) {
        Shutdown();
        return false;
    }

    // 步骤 3：初始化 Device 级别函数指针（NVRHI 静态库依赖此全局分发器）
    VULKAN_HPP_DEFAULT_DISPATCHER.init(vk::Device(m_device));

    // 步骤 4：创建 NVRHI Vulkan 设备并按需包裹 NVRHI 验证层
    m_messageCallback = new NvrhiLogCallback(&m_validationErrorCount);

    nvrhi::vulkan::DeviceDesc desc;
    desc.errorCB = m_messageCallback;
    desc.instance = m_instance;
    desc.physicalDevice = m_physicalDevice;
    desc.device = m_device;
    desc.graphicsQueue = m_graphicsQueue;
    desc.graphicsQueueIndex = static_cast<int>(m_graphicsQueueFamily);

    static const char* kDeviceExts[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    if (!m_headless) {
        desc.deviceExtensions = kDeviceExts;
        desc.numDeviceExtensions = 1;
    }
    if (!m_enabledInstanceExtensions.empty()) {
        desc.instanceExtensions = m_enabledInstanceExtensions.data();
        desc.numInstanceExtensions = m_enabledInstanceExtensions.size();
    }

    m_vkNvrhiDevice = nvrhi::vulkan::createDevice(desc);
    if (!m_vkNvrhiDevice) {
        VIPTERRA_LOG_ERROR("Vulkan", "Failed to create NVRHI Vulkan device");
        Shutdown();
        return false;
    }

    if (config.enableValidation) {
        m_nvrhiDevice = nvrhi::validation::createValidationLayer(m_vkNvrhiDevice);
    } else {
        m_nvrhiDevice = m_vkNvrhiDevice;
    }

    // 步骤 5：窗口模式下创建交换链、帧同步信号量与 CPU-GPU 帧围栏
    if (!m_headless && window) {
        const std::uint32_t w = static_cast<std::uint32_t>(std::max(1, window->GetWidth()));
        const std::uint32_t h = static_cast<std::uint32_t>(std::max(1, window->GetHeight()));
        if (!CreateSwapChain(w, h, m_vsync)) {
            Shutdown();
            return false;
        }
        VkSemaphoreCreateInfo semInfo{};
        semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        for (std::uint32_t i = 0; i < kMaxFramesInFlight; ++i) {
            if (DVK(vkCreateSemaphore)(m_device, &semInfo, nullptr, &m_acquireSemaphores[i]) != VK_SUCCESS) {
                VIPTERRA_LOG_ERROR("Vulkan", "Failed to create swapchain acquire semaphore");
                Shutdown();
                return false;
            }
            m_frameQueries[i] = m_nvrhiDevice->createEventQuery();
            m_frameQueryPending[i] = false;
        }
        m_presentSyncCmd = m_nvrhiDevice->createCommandList();
    }

    m_initialized = true;
    VIPTERRA_LOG_INFO("Vulkan", "NVRHI Vulkan initialized | GPU: ", m_gpuName,
                      " | Mode: ", m_headless ? "Headless" : "Windowed");
    return true;
}

bool VulkanContext::CreateInstance(const VulkanContextConfig& config) {
    std::uint32_t availExtCount = 0;
    DVK(vkEnumerateInstanceExtensionProperties)(nullptr, &availExtCount, nullptr);
    std::vector<VkExtensionProperties> availExts(availExtCount);
    DVK(vkEnumerateInstanceExtensionProperties)(nullptr, &availExtCount, availExts.data());

    std::uint32_t availLayerCount = 0;
    DVK(vkEnumerateInstanceLayerProperties)(&availLayerCount, nullptr);
    std::vector<VkLayerProperties> availLayers(availLayerCount);
    DVK(vkEnumerateInstanceLayerProperties)(&availLayerCount, availLayers.data());

    std::vector<std::string> ownedGlfwExts;
    std::vector<const char*> exts;
    if (!m_headless) {
        ownedGlfwExts = Window::GetRequiredVulkanInstanceExtensions();
        for (const auto& e : ownedGlfwExts) exts.push_back(e.c_str());
    }

#if defined(__APPLE__)
    if (HasExtension(availExts, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
        exts.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
    }
#endif
    if (HasExtension(availExts, VK_EXT_DEBUG_UTILS_EXTENSION_NAME)) {
        exts.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    }
    m_enabledInstanceExtensions = exts;

    std::vector<const char*> layers;
    // 若系统安装了 LunarG Validation Layer 则自动启用，未安装时依赖 NVRHI 内置验证层
    if (config.enableValidation && HasLayer(availLayers, "VK_LAYER_KHRONOS_validation")) {
        layers.push_back("VK_LAYER_KHRONOS_validation");
    }

    VkApplicationInfo appInfo{};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = config.appName.c_str();
    appInfo.applicationVersion = VK_MAKE_API_VERSION(0, 1, 0, 0);
    appInfo.pEngineName = "VIPTERRA";
    appInfo.engineVersion = VK_MAKE_API_VERSION(0, 1, 0, 0);
    appInfo.apiVersion = VK_API_VERSION_1_2;

    VkInstanceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &appInfo;
    ci.enabledExtensionCount = static_cast<std::uint32_t>(exts.size());
    ci.ppEnabledExtensionNames = exts.data();
    ci.enabledLayerCount = static_cast<std::uint32_t>(layers.size());
    ci.ppEnabledLayerNames = layers.data();
#if defined(__APPLE__)
    if (HasExtension(availExts, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
        ci.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    }
#endif

    const VkResult res = DVK(vkCreateInstance)(&ci, nullptr, &m_instance);
    if (res != VK_SUCCESS) {
        VIPTERRA_LOG_ERROR("Vulkan", "vkCreateInstance failed, VkResult=", static_cast<int>(res));
        return false;
    }
    return true;
}

bool VulkanContext::CreateSurface(Window* window) {
    if (!window || !window->GetNativeHandle()) return false;
    const VkResult res = glfwCreateWindowSurface(m_instance, window->GetNativeHandle(), nullptr, &m_surface);
    if (res != VK_SUCCESS) {
        VIPTERRA_LOG_ERROR("Vulkan", "glfwCreateWindowSurface failed, VkResult=", static_cast<int>(res));
        return false;
    }
    return true;
}

bool VulkanContext::PickPhysicalDevice() {
    std::uint32_t count = 0;
    DVK(vkEnumeratePhysicalDevices)(m_instance, &count, nullptr);
    if (count == 0) {
        VIPTERRA_LOG_ERROR("Vulkan", "No Vulkan-capable physical GPU detected!");
        return false;
    }
    std::vector<VkPhysicalDevice> gpus(count);
    DVK(vkEnumeratePhysicalDevices)(m_instance, &count, gpus.data());

    int bestScore = -1;
    VkPhysicalDevice bestGpu = VK_NULL_HANDLE;
    std::uint32_t bestFamily = 0;

    for (VkPhysicalDevice gpu : gpus) {
        VkPhysicalDeviceProperties props{};
        DVK(vkGetPhysicalDeviceProperties)(gpu, &props);
        if (props.apiVersion < VK_API_VERSION_1_2) continue;

        VkPhysicalDeviceVulkan12Features vk12Feat{};
        vk12Feat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        VkPhysicalDeviceFeatures2 feat2{};
        feat2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        feat2.pNext = &vk12Feat;
        if (DVK(vkGetPhysicalDeviceFeatures2)) {
            DVK(vkGetPhysicalDeviceFeatures2)(gpu, &feat2);
            if (!vk12Feat.timelineSemaphore) continue;
        }

        if (!m_headless) {
            std::uint32_t extCount = 0;
            DVK(vkEnumerateDeviceExtensionProperties)(gpu, nullptr, &extCount, nullptr);
            std::vector<VkExtensionProperties> availExts(extCount);
            DVK(vkEnumerateDeviceExtensionProperties)(gpu, nullptr, &extCount, availExts.data());
            if (!HasExtension(availExts, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) continue;
        }

        std::uint32_t qCount = 0;
        DVK(vkGetPhysicalDeviceQueueFamilyProperties)(gpu, &qCount, nullptr);
        std::vector<VkQueueFamilyProperties> queues(qCount);
        DVK(vkGetPhysicalDeviceQueueFamilyProperties)(gpu, &qCount, queues.data());

        int chosenFamily = -1;
        for (std::uint32_t i = 0; i < qCount; ++i) {
            if ((queues[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) !=
                (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) {
                continue;
            }
            if (!m_headless) {
                VkBool32 presentSupport = VK_FALSE;
                DVK(vkGetPhysicalDeviceSurfaceSupportKHR)(gpu, i, m_surface, &presentSupport);
                if (!presentSupport) continue;
            }
            chosenFamily = static_cast<int>(i);
            break;
        }
        if (chosenFamily < 0) continue;

        int score = 0;
        if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) score += 1000;
        else if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) score += 200;
        else score += 50;

        if (score > bestScore) {
            bestScore = score;
            bestGpu = gpu;
            bestFamily = static_cast<std::uint32_t>(chosenFamily);
            m_gpuName = props.deviceName;
        }
    }

    if (bestGpu == VK_NULL_HANDLE) {
        VIPTERRA_LOG_ERROR("Vulkan", "No GPU supports both graphics and present queues");
        return false;
    }

    m_physicalDevice = bestGpu;
    m_graphicsQueueFamily = bestFamily;
    return true;
}

bool VulkanContext::CreateLogicalDevice(const VulkanContextConfig& /*config*/) {
    std::uint32_t extCount = 0;
    DVK(vkEnumerateDeviceExtensionProperties)(m_physicalDevice, nullptr, &extCount, nullptr);
    std::vector<VkExtensionProperties> availExts(extCount);
    DVK(vkEnumerateDeviceExtensionProperties)(m_physicalDevice, nullptr, &extCount, availExts.data());

    std::vector<const char*> exts;
    if (!m_headless) {
        if (!HasExtension(availExts, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) {
            VIPTERRA_LOG_ERROR("Vulkan", "Physical device does not support VK_KHR_swapchain");
            return false;
        }
        exts.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    }
#if defined(__APPLE__)
    if (HasExtension(availExts, "VK_KHR_portability_subset")) {
        exts.push_back("VK_KHR_portability_subset");
    }
#endif

    const float queuePriority = 1.0f;
    VkDeviceQueueCreateInfo qci{};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = m_graphicsQueueFamily;
    qci.queueCount = 1;
    qci.pQueuePriorities = &queuePriority;

    VkPhysicalDeviceFeatures supported{};
    DVK(vkGetPhysicalDeviceFeatures)(m_physicalDevice, &supported);

    VkPhysicalDeviceFeatures enabled{};
    enabled.samplerAnisotropy = supported.samplerAnisotropy;
    enabled.fillModeNonSolid  = supported.fillModeNonSolid;
    enabled.independentBlend  = supported.independentBlend;
    enabled.fragmentStoresAndAtomics = supported.fragmentStoresAndAtomics;
    enabled.textureCompressionBC = supported.textureCompressionBC;

    // NVRHI Vulkan 后端核心依赖时间线信号量（Vulkan 1.2 核心特性）
    VkPhysicalDeviceVulkan12Features vk12{};
    vk12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    vk12.timelineSemaphore = VK_TRUE;

    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.pNext = &vk12;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = static_cast<std::uint32_t>(exts.size());
    dci.ppEnabledExtensionNames = exts.data();
    dci.pEnabledFeatures = &enabled;

    const VkResult res = DVK(vkCreateDevice)(m_physicalDevice, &dci, nullptr, &m_device);
    if (res != VK_SUCCESS) {
        VIPTERRA_LOG_ERROR("Vulkan", "vkCreateDevice failed, VkResult=", static_cast<int>(res));
        return false;
    }

    DVK(vkGetDeviceQueue)(m_device, m_graphicsQueueFamily, 0, &m_graphicsQueue);
    return true;
}

bool VulkanContext::CreateSwapChain(std::uint32_t width, std::uint32_t height, bool vsync) {
    if (m_headless || !m_surface) return true;

    VkSurfaceCapabilitiesKHR caps{};
    DVK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR)(m_physicalDevice, m_surface, &caps);

    std::uint32_t fmtCount = 0;
    DVK(vkGetPhysicalDeviceSurfaceFormatsKHR)(m_physicalDevice, m_surface, &fmtCount, nullptr);
    if (fmtCount == 0) {
        VIPTERRA_LOG_ERROR("Vulkan", "No surface formats available for swapchain");
        return false;
    }
    std::vector<VkSurfaceFormatKHR> formats(fmtCount);
    DVK(vkGetPhysicalDeviceSurfaceFormatsKHR)(m_physicalDevice, m_surface, &fmtCount, formats.data());

    // 优先选择 BGRA8_UNORM / RGBA8_UNORM，其次选任意 VkFormatToNvrhi 支持的格式
    auto isSupportedFormat = [](VkFormat fmt) {
        return fmt == VK_FORMAT_B8G8R8A8_UNORM || fmt == VK_FORMAT_B8G8R8A8_SRGB ||
               fmt == VK_FORMAT_R8G8B8A8_UNORM || fmt == VK_FORMAT_R8G8B8A8_SRGB;
    };
    VkSurfaceFormatKHR chosen = formats[0];
    bool foundSupported = false;
    for (const auto& f : formats) {
        if ((f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM) &&
            f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
            chosen = f;
            foundSupported = true;
            break;
        }
        if (!foundSupported && isSupportedFormat(f.format)) {
            chosen = f;
            foundSupported = true;
        }
    }

    std::uint32_t modeCount = 0;
    DVK(vkGetPhysicalDeviceSurfacePresentModesKHR)(m_physicalDevice, m_surface, &modeCount, nullptr);
    if (modeCount == 0) {
        VIPTERRA_LOG_ERROR("Vulkan", "No present modes available for swapchain");
        return false;
    }
    std::vector<VkPresentModeKHR> modes(modeCount);
    DVK(vkGetPhysicalDeviceSurfacePresentModesKHR)(m_physicalDevice, m_surface, &modeCount, modes.data());

    VkPresentModeKHR presentMode = VK_PRESENT_MODE_FIFO_KHR;
    if (!vsync) {
        for (auto m : modes) {
            if (m == VK_PRESENT_MODE_MAILBOX_KHR) { presentMode = m; break; }
            if (m == VK_PRESENT_MODE_IMMEDIATE_KHR) presentMode = m;
        }
    }

    VkExtent2D extent{};
    if (caps.currentExtent.width != UINT32_MAX) {
        extent = caps.currentExtent;
    } else {
        extent.width  = std::clamp(width,  caps.minImageExtent.width,  caps.maxImageExtent.width);
        extent.height = std::clamp(height, caps.minImageExtent.height, caps.maxImageExtent.height);
    }
    if (extent.width == 0 || extent.height == 0) {
        return false;
    }

    std::uint32_t imageCount = caps.minImageCount + 1;
    if (caps.maxImageCount > 0 && imageCount > caps.maxImageCount) {
        imageCount = caps.maxImageCount;
    }

    VkImageUsageFlags imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) {
        imageUsage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    }

    VkCompositeAlphaFlagBitsKHR compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    const VkCompositeAlphaFlagBitsKHR alphaCandidates[] = {
        VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
        VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
        VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR
    };
    for (auto cand : alphaCandidates) {
        if (caps.supportedCompositeAlpha & cand) {
            compositeAlpha = cand;
            break;
        }
    }

    VkSwapchainCreateInfoKHR sci{};
    sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sci.surface = m_surface;
    sci.minImageCount = imageCount;
    sci.imageFormat = chosen.format;
    sci.imageColorSpace = chosen.colorSpace;
    sci.imageExtent = extent;
    sci.imageArrayLayers = 1;
    sci.imageUsage = imageUsage;
    sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sci.preTransform = caps.currentTransform;
    sci.compositeAlpha = compositeAlpha;
    sci.presentMode = presentMode;
    sci.clipped = VK_TRUE;

    const VkResult res = DVK(vkCreateSwapchainKHR)(m_device, &sci, nullptr, &m_swapChain);
    if (res != VK_SUCCESS) {
        VIPTERRA_LOG_ERROR("Vulkan", "vkCreateSwapchainKHR failed, VkResult=", static_cast<int>(res));
        return false;
    }

    m_vkSwapChainFormat = chosen.format;
    m_swapChainFormat = VkFormatToNvrhi(chosen.format);
    m_swapChainWidth = extent.width;
    m_swapChainHeight = extent.height;

    std::uint32_t actualCount = 0;
    DVK(vkGetSwapchainImagesKHR)(m_device, m_swapChain, &actualCount, nullptr);
    m_swapChainImages.resize(actualCount);
    DVK(vkGetSwapchainImagesKHR)(m_device, m_swapChain, &actualCount, m_swapChainImages.data());

    m_swapChainTextures.clear();
    m_swapChainTextures.reserve(actualCount);
    for (std::uint32_t i = 0; i < actualCount; ++i) {
        nvrhi::TextureDesc td;
        td.width = m_swapChainWidth;
        td.height = m_swapChainHeight;
        td.format = m_swapChainFormat;
        td.isRenderTarget = true;
        td.initialState = nvrhi::ResourceStates::Present;
        td.keepInitialState = true;
        td.debugName = "SwapChainImage_" + std::to_string(i);
        m_swapChainTextures.push_back(
            m_nvrhiDevice->createHandleForNativeTexture(nvrhi::ObjectTypes::VK_Image, nvrhi::Object(m_swapChainImages[i]), td)
        );
    }

    m_presentSemaphores.resize(actualCount, VK_NULL_HANDLE);
    VkSemaphoreCreateInfo semInfo{};
    semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    for (std::uint32_t i = 0; i < actualCount; ++i) {
        if (DVK(vkCreateSemaphore)(m_device, &semInfo, nullptr, &m_presentSemaphores[i]) != VK_SUCCESS) {
            VIPTERRA_LOG_ERROR("Vulkan", "Failed to create swapchain present semaphore");
            DestroySwapChain();
            return false;
        }
    }
    return true;
}

void VulkanContext::DestroySwapChain() {
    m_swapChainTextures.clear();
    m_swapChainImages.clear();
    if (m_device != VK_NULL_HANDLE) {
        for (VkSemaphore sem : m_presentSemaphores) {
            if (sem != VK_NULL_HANDLE) {
                DVK(vkDestroySemaphore)(m_device, sem, nullptr);
            }
        }
    }
    m_presentSemaphores.clear();
    if (m_swapChain != VK_NULL_HANDLE && m_device != VK_NULL_HANDLE) {
        DVK(vkDestroySwapchainKHR)(m_device, m_swapChain, nullptr);
        m_swapChain = VK_NULL_HANDLE;
    }
}

bool VulkanContext::ResizeSwapChain(std::uint32_t width, std::uint32_t height) {
    if (m_headless || width == 0 || height == 0) return true;
    VkSurfaceCapabilitiesKHR caps{};
    DVK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR)(m_physicalDevice, m_surface, &caps);
    if (caps.currentExtent.width == 0 || caps.currentExtent.height == 0) {
        return true;
    }
    WaitIdle();
    for (std::uint32_t i = 0; i < kMaxFramesInFlight; ++i) {
        if (m_frameQueryPending[i] && m_nvrhiDevice && m_frameQueries[i]) {
            m_nvrhiDevice->resetEventQuery(m_frameQueries[i]);
        }
        m_frameQueryPending[i] = false;
    }
    DestroySwapChain();
    return CreateSwapChain(width, height, m_vsync);
}

bool VulkanContext::BeginFrame(std::uint32_t& outImageIndex) {
    if (m_headless) {
        outImageIndex = 0;
        return true;
    }
    if (m_swapChain == VK_NULL_HANDLE) return false;

    const std::uint32_t slot = m_frameIndex % kMaxFramesInFlight;
    // 等待当前 Flight 槽位对应的 GPU 帧完全执行完毕，再复用该槽位信号量与 volatile UBO
    if (m_frameQueryPending[slot] && m_frameQueries[slot]) {
        m_nvrhiDevice->waitEventQuery(m_frameQueries[slot]);
        m_nvrhiDevice->resetEventQuery(m_frameQueries[slot]);
        m_frameQueryPending[slot] = false;
        m_nvrhiDevice->runGarbageCollection();
    }

    const VkSemaphore acquireSem = m_acquireSemaphores[slot];
    const VkResult res = DVK(vkAcquireNextImageKHR)(m_device, m_swapChain, UINT64_MAX, acquireSem, VK_NULL_HANDLE, &m_currentImageIndex);
    if (res == VK_ERROR_OUT_OF_DATE_KHR) {
        return false;
    }
    if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR) {
        VIPTERRA_LOG_ERROR("Vulkan", "vkAcquireNextImageKHR failed: ", static_cast<int>(res));
        return false;
    }

    // 告知 NVRHI 队列在执行后续渲染命令前等待 acquire 信号量
    m_vkNvrhiDevice->queueWaitForSemaphore(nvrhi::CommandQueue::Graphics, acquireSem, 0);
    outImageIndex = m_currentImageIndex;
    return true;
}

void VulkanContext::QueueSignalPresentSemaphore() {
    if (m_headless || m_swapChain == VK_NULL_HANDLE || !m_vkNvrhiDevice) return;
    if (m_currentImageIndex < m_presentSemaphores.size()) {
        m_vkNvrhiDevice->queueSignalSemaphore(
            nvrhi::CommandQueue::Graphics, m_presentSemaphores[m_currentImageIndex], 0
        );
    }
}

bool VulkanContext::EndFrame(bool presentAlreadySignaled) {
    if (m_headless) {
        if (m_nvrhiDevice) {
            m_nvrhiDevice->waitForIdle();
            m_nvrhiDevice->runGarbageCollection();
        }
        return true;
    }
    if (m_swapChain == VK_NULL_HANDLE || m_currentImageIndex >= m_presentSemaphores.size()) return false;

    const std::uint32_t slot = m_frameIndex % kMaxFramesInFlight;
    const VkSemaphore presentSem = m_presentSemaphores[m_currentImageIndex];
    if (!presentAlreadySignaled) {
        m_vkNvrhiDevice->queueSignalSemaphore(nvrhi::CommandQueue::Graphics, presentSem, 0);

        // 非直出路径（如编辑器 ImGui 叠加）复用轻量空命令列表触发 present 信号量
        m_presentSyncCmd->open();
        m_presentSyncCmd->close();
        m_nvrhiDevice->executeCommandList(m_presentSyncCmd);
    }
    if (m_frameQueries[slot]) {
        m_nvrhiDevice->setEventQuery(m_frameQueries[slot], nvrhi::CommandQueue::Graphics);
        m_frameQueryPending[slot] = true;
    }

    VkPresentInfoKHR pi{};
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &presentSem;
    pi.swapchainCount = 1;
    pi.pSwapchains = &m_swapChain;
    pi.pImageIndices = &m_currentImageIndex;

    const VkResult res = DVK(vkQueuePresentKHR)(m_graphicsQueue, &pi);
    ++m_frameIndex;

    if (res == VK_ERROR_OUT_OF_DATE_KHR || res == VK_SUBOPTIMAL_KHR) {
        return false;
    }
    return res == VK_SUCCESS;
}

void VulkanContext::WaitIdle() {
    if (m_nvrhiDevice) {
        m_nvrhiDevice->waitForIdle();
    } else if (m_device != VK_NULL_HANDLE) {
        DVK(vkDeviceWaitIdle)(m_device);
    }
}

nvrhi::TextureHandle VulkanContext::GetSwapChainTexture(std::uint32_t index) const {
    if (index < m_swapChainTextures.size()) {
        return m_swapChainTextures[index];
    }
    return nullptr;
}

bool VulkanContext::ReadbackTextureRGBA8(nvrhi::ITexture* texture, ImageDataRGBA8& outImage) {
    if (!m_nvrhiDevice || !texture) return false;

    const auto& desc = texture->getDesc();
    if (desc.width == 0 || desc.height == 0) return false;
    if (desc.format != nvrhi::Format::RGBA8_UNORM &&
        desc.format != nvrhi::Format::SRGBA8_UNORM &&
        desc.format != nvrhi::Format::BGRA8_UNORM &&
        desc.format != nvrhi::Format::SBGRA8_UNORM) {
        VIPTERRA_LOG_ERROR("Vulkan", "ReadbackTextureRGBA8 supports only 8-bit 4-channel RGBA/BGRA formats");
        return false;
    }

    nvrhi::TextureDesc stagingDesc = desc;
    stagingDesc.debugName = "ReadbackStaging";
    stagingDesc.isRenderTarget = false;
    stagingDesc.isShaderResource = false;
    stagingDesc.isUAV = false;
    stagingDesc.initialState = nvrhi::ResourceStates::CopyDest;
    stagingDesc.keepInitialState = true;

    nvrhi::StagingTextureHandle staging = m_nvrhiDevice->createStagingTexture(stagingDesc, nvrhi::CpuAccessMode::Read);
    if (!staging) return false;

    nvrhi::CommandListHandle cmd = m_nvrhiDevice->createCommandList();
    cmd->open();
    cmd->copyTexture(staging, nvrhi::TextureSlice{}, texture, nvrhi::TextureSlice{});
    cmd->close();
    m_nvrhiDevice->executeCommandList(cmd);
    m_nvrhiDevice->waitForIdle();
    m_nvrhiDevice->runGarbageCollection();

    std::size_t rowPitch = 0;
    const void* mapped = m_nvrhiDevice->mapStagingTexture(staging, nvrhi::TextureSlice{}, nvrhi::CpuAccessMode::Read, &rowPitch);
    if (!mapped) return false;
    if (rowPitch < static_cast<std::size_t>(desc.width) * 4u) {
        m_nvrhiDevice->unmapStagingTexture(staging);
        return false;
    }

    outImage.width = static_cast<int>(desc.width);
    outImage.height = static_cast<int>(desc.height);
    outImage.srgb = true;
    outImage.pixels.resize(static_cast<std::size_t>(desc.width) * desc.height * 4);

    const bool isBgra = (desc.format == nvrhi::Format::BGRA8_UNORM || desc.format == nvrhi::Format::SBGRA8_UNORM);
    const auto* srcBytes = static_cast<const std::uint8_t*>(mapped);
    for (std::uint32_t y = 0; y < desc.height; ++y) {
        const std::uint8_t* srcRow = srcBytes + static_cast<std::size_t>(y) * rowPitch;
        std::uint8_t* dstRow = outImage.pixels.data() + static_cast<std::size_t>(y) * desc.width * 4;
        if (!isBgra) {
            std::memcpy(dstRow, srcRow, static_cast<std::size_t>(desc.width) * 4);
        } else {
            for (std::uint32_t x = 0; x < desc.width; ++x) {
                dstRow[x * 4 + 0] = srcRow[x * 4 + 2];
                dstRow[x * 4 + 1] = srcRow[x * 4 + 1];
                dstRow[x * 4 + 2] = srcRow[x * 4 + 0];
                dstRow[x * 4 + 3] = srcRow[x * 4 + 3];
            }
        }
    }

    m_nvrhiDevice->unmapStagingTexture(staging);
    return true;
}

bool VulkanContext::SaveTextureToPng(nvrhi::ITexture* texture, const std::string& path) {
    ImageDataRGBA8 img;
    if (!ReadbackTextureRGBA8(texture, img)) return false;
    return ImageIO::SavePngRGBA8(FileSystem::ResolveWritePath(path), img.width, img.height, img.pixels.data());
}

void VulkanContext::Shutdown() {
    if (!m_initialized && m_instance == VK_NULL_HANDLE) return;

    WaitIdle();
    m_presentSyncCmd = nullptr;
    for (std::uint32_t i = 0; i < kMaxFramesInFlight; ++i) {
        m_frameQueries[i] = nullptr;
        m_frameQueryPending[i] = false;
    }
    DestroySwapChain();

    if (m_device != VK_NULL_HANDLE) {
        for (std::uint32_t i = 0; i < kMaxFramesInFlight; ++i) {
            if (m_acquireSemaphores[i] != VK_NULL_HANDLE) {
                DVK(vkDestroySemaphore)(m_device, m_acquireSemaphores[i], nullptr);
                m_acquireSemaphores[i] = VK_NULL_HANDLE;
            }
        }
    }

    m_nvrhiDevice = nullptr;
    m_vkNvrhiDevice = nullptr;

    delete static_cast<NvrhiLogCallback*>(m_messageCallback);
    m_messageCallback = nullptr;

    if (m_device != VK_NULL_HANDLE) {
        DVK(vkDestroyDevice)(m_device, nullptr);
        m_device = VK_NULL_HANDLE;
    }
    if (m_surface != VK_NULL_HANDLE && m_instance != VK_NULL_HANDLE) {
        DVK(vkDestroySurfaceKHR)(m_instance, m_surface, nullptr);
        m_surface = VK_NULL_HANDLE;
    }
    if (m_instance != VK_NULL_HANDLE) {
        DVK(vkDestroyInstance)(m_instance, nullptr);
        m_instance = VK_NULL_HANDLE;
    }

    m_physicalDevice = VK_NULL_HANDLE;
    m_graphicsQueue = VK_NULL_HANDLE;
    m_initialized = false;
}

} // namespace vipterra
