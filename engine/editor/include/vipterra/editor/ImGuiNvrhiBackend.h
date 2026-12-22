#pragma once
/**
 * @file ImGuiNvrhiBackend.h
 * @brief 自研原生 NVRHI Dear ImGui 渲染后端
 * @details 仅存在于 vipterra_editor_lib 中，与 Vulkan 底层解耦，支持在 ImGui 窗口内直接嵌入 3D 视口纹理
 */

#include <imgui.h>
#include <nvrhi/nvrhi.h>

#include <cstdint>
#include <unordered_map>

namespace vipterra::editor {

class ImGuiNvrhiBackend {
public:
    bool Initialize(nvrhi::IDevice* device, nvrhi::Format renderTargetFormat);
    void Shutdown();

    /// 将当前帧 ImDrawData 渲染到指定 NVRHI 后备缓冲纹理
    void RenderDrawData(ImDrawData* drawData, nvrhi::ITexture* targetTexture);

    /// 清理交换链后备缓冲帧缓存（交换链重建或退出前调用）
    void ClearFramebufferCache();

    /// 为任意 3D 视口或贴图生成可传递给 ImGui::Image 的句柄
    ImTextureID RegisterTexture(nvrhi::ITexture* texture);

private:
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

    nvrhi::BufferHandle m_vertexBuffer;
    nvrhi::BufferHandle m_indexBuffer;
    std::size_t m_vbSize = 0;
    std::size_t m_ibSize = 0;

    nvrhi::CommandListHandle m_cmdList;
    std::unordered_map<nvrhi::ITexture*, nvrhi::FramebufferHandle> m_targetFbs;
    std::unordered_map<nvrhi::ITexture*, nvrhi::BindingSetHandle> m_textureBindingCache;
    bool m_initialized = false;
};

} // namespace vipterra::editor
