#pragma once
/**
 * @file ImGuiNvrhiBackend.h
 * @brief 自研原生 NVRHI Dear ImGui 渲染后端
 * @details 仅存在于 vipterra_editor_lib 中，与 Vulkan 底层解耦，支持在 ImGui 窗口内直接嵌入 3D 视口纹理
 */

#include <imgui.h>
#include <nvrhi/nvrhi.h>

#include <array>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace vipterra::editor {

class ImGuiNvrhiBackend {
public:
    bool Initialize(nvrhi::IDevice* device, nvrhi::Format renderTargetFormat);
    void Shutdown();

    /// 将当前帧 ImDrawData 渲染到指定 NVRHI 后备缓冲纹理
    void RenderDrawData(ImDrawData* drawData, nvrhi::ITexture* targetTexture);

    /// 清理交换链后备缓冲帧缓存（交换链重建或退出前调用）
    void ClearFramebufferCache();

    /// 注销已销毁或重建的纹理绑定（防止视口 Resize 时旧纹理被 BindingSet 强引用泄漏显存）
    void UnregisterTexture(nvrhi::ITexture* texture);

    /// 清空全部非内置字体的纹理绑定缓存
    void ClearTextureBindingCache();

    /// 查询当前缓存的纹理绑定数（用于泄漏回归校验与内存统计）
    std::size_t GetCachedTextureBindingCount() const noexcept { return m_textureBindingCache.size(); }

    /// 为任意 3D 视口或贴图生成可传递给 ImGui::Image 的句柄
    ImTextureID RegisterTexture(nvrhi::ITexture* texture);

private:
    static constexpr std::size_t kFrameRingCount = 3u;

    struct CachedFbEntry {
        nvrhi::FramebufferHandle fb;
        std::uint64_t lastUsedFrame = 0;
    };
    struct CachedBindingEntry {
        nvrhi::BindingSetHandle bindingSet;
        std::uint64_t lastUsedFrame = 0;
    };
    struct RetiredBuffer {
        std::uint64_t retireFrame = 0;
        nvrhi::BufferHandle buffer;
    };

    bool CreateFontTexture();
    bool CreatePipeline(nvrhi::Format format);

    nvrhi::IDevice* m_device = nullptr;
    nvrhi::Format m_targetFormat = nvrhi::Format::BGRA8_UNORM;

    nvrhi::ShaderHandle m_vs;
    nvrhi::ShaderHandle m_ps;
    nvrhi::InputLayoutHandle m_inputLayout;
    nvrhi::BindingLayoutHandle m_bindingLayout;
    nvrhi::GraphicsPipelineHandle m_pipeline;
    nvrhi::SamplerHandle m_sampler;
    nvrhi::TextureHandle m_fontTexture;
    nvrhi::BufferHandle m_constantBuffer;

    std::array<nvrhi::BufferHandle, kFrameRingCount> m_vertexBuffers{};
    std::array<nvrhi::BufferHandle, kFrameRingCount> m_indexBuffers{};
    std::array<std::size_t, kFrameRingCount> m_vbSizes{};
    std::array<std::size_t, kFrameRingCount> m_ibSizes{};
    std::vector<RetiredBuffer> m_retiredBuffers;
    std::vector<ImDrawVert> m_vtxUpload;
    std::vector<ImDrawIdx> m_idxUpload;

    nvrhi::CommandListHandle m_cmdList;
    std::unordered_map<nvrhi::ITexture*, CachedFbEntry> m_targetFbs;
    std::unordered_map<nvrhi::ITexture*, CachedBindingEntry> m_textureBindingCache;
    std::uint64_t m_frameCounter = 0;
    bool m_initialized = false;
};

} // namespace vipterra::editor
