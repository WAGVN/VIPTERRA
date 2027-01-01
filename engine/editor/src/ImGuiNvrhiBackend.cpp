/**
 * @file ImGuiNvrhiBackend.cpp
 * @brief 自研原生 NVRHI Dear ImGui 渲染后端实现
 */

#include "vipterra/editor/ImGuiNvrhiBackend.h"
#include "vipterra/core/Log.h"
#include "vipterra/rhi/ShaderCompiler.h"
#include "vipterra/rhi/VulkanContext.h"

#include <algorithm>
#include <cstring>

namespace vipterra::editor {

namespace {
struct ImGuiUboData {
    float scale[2];
    float translate[2];
};
} // namespace

bool ImGuiNvrhiBackend::Initialize(nvrhi::IDevice* device, nvrhi::Format renderTargetFormat) {
    if (m_initialized) return true;
    m_device = device;
    m_targetFormat = renderTargetFormat;
    if (!m_device) return false;

    m_sampler = m_device->createSampler(
        nvrhi::SamplerDesc()
            .setAllFilters(true)
            .setAllAddressModes(nvrhi::SamplerAddressMode::ClampToEdge)
    );

    m_constantBuffer = m_device->createBuffer(
        nvrhi::BufferDesc()
            .setByteSize(sizeof(ImGuiUboData))
            .setIsConstantBuffer(true)
            .setIsVolatile(true)
            .setMaxVersions(16)
            .setDebugName("ImGuiUBO")
    );

    if (!CreatePipeline(renderTargetFormat) || !CreateFontTexture()) {
        Shutdown();
        return false;
    }
    m_cmdList = m_device->createCommandList();
    if (!m_cmdList) {
        Shutdown();
        return false;
    }

    ImGuiIO& io = ImGui::GetIO();
    io.BackendRendererName = "VIPTERRA_ImGuiNvrhi";
    io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset;

    m_initialized = true;
    VIPTERRA_LOG_INFO("ImGuiNvrhi", "Custom NVRHI Dear ImGui render backend initialized");
    return true;
}

bool ImGuiNvrhiBackend::CreatePipeline(nvrhi::Format format) {
    m_vs = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/imgui.vert", ShaderStage::Vertex);
    m_ps = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/imgui.frag", ShaderStage::Fragment);
    if (!m_vs || !m_ps) {
        VIPTERRA_LOG_ERROR("ImGuiNvrhi", "ImGui shader compilation failed");
        return false;
    }

    nvrhi::VertexAttributeDesc attrs[3]{};
    attrs[0].setName("POSITION").setFormat(nvrhi::Format::RG32_FLOAT).setOffset(offsetof(ImDrawVert, pos)).setElementStride(sizeof(ImDrawVert));
    attrs[1].setName("TEXCOORD").setFormat(nvrhi::Format::RG32_FLOAT).setOffset(offsetof(ImDrawVert, uv)).setElementStride(sizeof(ImDrawVert));
    attrs[2].setName("COLOR").setFormat(nvrhi::Format::RGBA8_UNORM).setOffset(offsetof(ImDrawVert, col)).setElementStride(sizeof(ImDrawVert));
    m_inputLayout = m_device->createInputLayout(attrs, 3);

    m_bindingLayout = m_device->createBindingLayout(
        nvrhi::BindingLayoutDesc()
            .setVisibility(nvrhi::ShaderType::All)
            .setRegisterSpaceAndDescriptorSet(0)
            .setBindingOffsets(ZeroVulkanBindingOffsets())
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::Sampler(1))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))
    );

    nvrhi::FramebufferInfo fbi;
    fbi.addColorFormat(format);

    nvrhi::GraphicsPipelineDesc pso;
    pso.VS = m_vs;
    pso.PS = m_ps;
    pso.inputLayout = m_inputLayout;
    pso.bindingLayouts = { m_bindingLayout };
    pso.primType = nvrhi::PrimitiveType::TriangleList;
    pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::None;
    pso.renderState.depthStencilState.depthTestEnable = false;
    pso.renderState.depthStencilState.depthWriteEnable = false;
    pso.renderState.blendState.targets[0]
        .setBlendEnable(true)
        .setSrcBlend(nvrhi::BlendFactor::SrcAlpha)
        .setDestBlend(nvrhi::BlendFactor::InvSrcAlpha)
        .setBlendOp(nvrhi::BlendOp::Add)
        .setSrcBlendAlpha(nvrhi::BlendFactor::One)
        .setDestBlendAlpha(nvrhi::BlendFactor::InvSrcAlpha);

    m_pipeline = m_device->createGraphicsPipeline(pso, fbi);
    return m_pipeline != nullptr;
}

bool ImGuiNvrhiBackend::CreateFontTexture() {
    ImGuiIO& io = ImGui::GetIO();
    unsigned char* pixels = nullptr;
    int width = 0, height = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
    if (!pixels || width <= 0 || height <= 0) return false;

    nvrhi::TextureDesc td;
    td.width = static_cast<std::uint32_t>(width);
    td.height = static_cast<std::uint32_t>(height);
    td.format = nvrhi::Format::RGBA8_UNORM;
    td.isShaderResource = true;
    td.initialState = nvrhi::ResourceStates::ShaderResource;
    td.keepInitialState = true;
    td.debugName = "ImGuiFontAtlas";
    m_fontTexture = m_device->createTexture(td);
    if (!m_fontTexture) return false;

    auto cmd = m_device->createCommandList();
    if (!cmd) return false;
    cmd->open();
    cmd->writeTexture(m_fontTexture, 0, 0, pixels, static_cast<std::size_t>(width) * 4);
    cmd->close();
    m_device->executeCommandList(cmd);

    io.Fonts->SetTexID(RegisterTexture(m_fontTexture));
    io.Fonts->ClearTexData(); // 已上传至 GPU，释放 CPU 侧 RGBA 图集副本
    return true;
}

ImTextureID ImGuiNvrhiBackend::RegisterTexture(nvrhi::ITexture* texture) {
    if (!texture) return static_cast<ImTextureID>(0);
    auto it = m_textureBindingCache.find(texture);
    if (it == m_textureBindingCache.end()) {
        nvrhi::BindingSetHandle bs = m_device->createBindingSet(
            nvrhi::BindingSetDesc()
                .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_constantBuffer))
                .addItem(nvrhi::BindingSetItem::Sampler(1, m_sampler))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(2, texture)),
            m_bindingLayout
        );
        m_textureBindingCache.emplace(texture, CachedBindingEntry{bs, m_frameCounter});
    } else {
        it->second.lastUsedFrame = m_frameCounter;
    }
    return reinterpret_cast<ImTextureID>(texture);
}

void ImGuiNvrhiBackend::UnregisterTexture(nvrhi::ITexture* texture) {
    if (!texture || texture == m_fontTexture.Get()) return;
    m_textureBindingCache.erase(texture);
    m_targetFbs.erase(texture);
}

void ImGuiNvrhiBackend::ClearTextureBindingCache() {
    for (auto it = m_textureBindingCache.begin(); it != m_textureBindingCache.end();) {
        if (it->first != m_fontTexture.Get()) {
            it = m_textureBindingCache.erase(it);
        } else {
            ++it;
        }
    }
}

void ImGuiNvrhiBackend::RenderDrawData(ImDrawData* drawData, nvrhi::ITexture* targetTexture) {
    if (!m_initialized || !drawData || !targetTexture) return;

    const int fbWidth  = static_cast<int>(drawData->DisplaySize.x * drawData->FramebufferScale.x);
    const int fbHeight = static_cast<int>(drawData->DisplaySize.y * drawData->FramebufferScale.y);
    if (fbWidth <= 0 || fbHeight <= 0 || drawData->TotalVtxCount == 0 || drawData->TotalIdxCount == 0) {
        return;
    }
    ++m_frameCounter;
    m_retiredBuffers.erase(
        std::remove_if(m_retiredBuffers.begin(), m_retiredBuffers.end(),
            [&](const RetiredBuffer& rb) { return m_frameCounter >= rb.retireFrame; }),
        m_retiredBuffers.end()
    );
    const std::size_t ringSlot = static_cast<std::size_t>(m_frameCounter % kFrameRingCount);

    // 交换链格式变动时重建管线（清空全部绑定缓存以匹配新布局）
    const auto targetDesc = targetTexture->getDesc();
    const auto targetFormat = targetDesc.format;
    if (targetFormat != m_targetFormat) {
        m_targetFormat = targetFormat;
        m_targetFbs.clear();
        m_textureBindingCache.clear();
        if (!CreatePipeline(targetFormat)) {
            return;
        }
    }
    if (!m_pipeline) return;

    const int clipW = std::min(fbWidth, static_cast<int>(targetDesc.width));
    const int clipH = std::min(fbHeight, static_cast<int>(targetDesc.height));
    if (clipW <= 0 || clipH <= 0) return;

    // 按需扩容当前帧环槽位的动态顶点与索引缓冲，杜绝 3 帧并发 flight 写入竞争
    const std::size_t idxCount = static_cast<std::size_t>(drawData->TotalIdxCount);
    const std::size_t reqVbSize = static_cast<std::size_t>(drawData->TotalVtxCount) * sizeof(ImDrawVert);
    const std::size_t reqIbSize = idxCount * sizeof(ImDrawIdx);
    const std::size_t alignedIbSize = (reqIbSize + 3u) & ~std::size_t(3u); // NVRHI writeBuffer 要求 4 字节对齐
    const std::size_t paddedIdxCount = (alignedIbSize + sizeof(ImDrawIdx) - 1u) / sizeof(ImDrawIdx);
    nvrhi::BufferHandle& vb = m_vertexBuffers[ringSlot];
    nvrhi::BufferHandle& ib = m_indexBuffers[ringSlot];
    std::size_t& vbCap = m_vbSizes[ringSlot];
    std::size_t& ibCap = m_ibSizes[ringSlot];
    if (!vb || reqVbSize > vbCap) {
        if (vb) m_retiredBuffers.push_back({m_frameCounter + kFrameRingCount + 1u, std::move(vb)});
        vbCap = reqVbSize + 1024 * sizeof(ImDrawVert);
        vb = m_device->createBuffer(
            nvrhi::BufferDesc().setByteSize(vbCap).setIsVertexBuffer(true)
                .setInitialState(nvrhi::ResourceStates::VertexBuffer).setKeepInitialState(true).setDebugName("ImGuiVB")
        );
    }
    if (!ib || alignedIbSize > ibCap) {
        if (ib) m_retiredBuffers.push_back({m_frameCounter + kFrameRingCount + 1u, std::move(ib)});
        ibCap = alignedIbSize + 2048 * sizeof(ImDrawIdx);
        ib = m_device->createBuffer(
            nvrhi::BufferDesc().setByteSize(ibCap).setIsIndexBuffer(true)
                .setInitialState(nvrhi::ResourceStates::IndexBuffer).setKeepInitialState(true).setDebugName("ImGuiIB")
        );
    }

    m_vtxUpload.resize(static_cast<std::size_t>(drawData->TotalVtxCount));
    m_idxUpload.resize(paddedIdxCount);
    ImDrawVert* vtxDst = m_vtxUpload.data();
    ImDrawIdx* idxDst = m_idxUpload.data();
    for (int n = 0; n < drawData->CmdListsCount; ++n) {
        const ImDrawList* cl = drawData->CmdLists[n];
        std::memcpy(vtxDst, cl->VtxBuffer.Data, static_cast<std::size_t>(cl->VtxBuffer.Size) * sizeof(ImDrawVert));
        std::memcpy(idxDst, cl->IdxBuffer.Data, static_cast<std::size_t>(cl->IdxBuffer.Size) * sizeof(ImDrawIdx));
        vtxDst += cl->VtxBuffer.Size;
        idxDst += cl->IdxBuffer.Size;
    }
    for (std::size_t p = idxCount; p < paddedIdxCount; ++p) {
        m_idxUpload[p] = 0;
    }

    if (!m_cmdList) m_cmdList = m_device->createCommandList();
    if (!vb || !ib || !m_cmdList) return;
    m_cmdList->open();
    nvrhi::CommandListHandle cmd = m_cmdList;
    cmd->writeBuffer(vb, m_vtxUpload.data(), reqVbSize);
    cmd->writeBuffer(ib, m_idxUpload.data(), alignedIbSize);

    // 正交投影映射到 NVRHI NDC（NVRHI 对齐 D3D 约定：y=+1 为屏幕顶部，y=-1 为屏幕底部）
    // 将 ImGui 屏幕坐标 (0,0)=左上、(W,H)=右下 正确映射至 (-1,+1) .. (+1,-1)
    ImGuiUboData ubo{};
    ubo.scale[0] = 2.0f / drawData->DisplaySize.x;
    ubo.scale[1] = -2.0f / drawData->DisplaySize.y;
    ubo.translate[0] = -1.0f - drawData->DisplayPos.x * ubo.scale[0];
    ubo.translate[1] = 1.0f - drawData->DisplayPos.y * ubo.scale[1];
    cmd->writeBuffer(m_constantBuffer, &ubo, sizeof(ubo));

    auto& fbEntry = m_targetFbs[targetTexture];
    if (!fbEntry.fb) {
        fbEntry.fb = m_device->createFramebuffer(nvrhi::FramebufferDesc().addColorAttachment(targetTexture));
    }
    fbEntry.lastUsedFrame = m_frameCounter;
    nvrhi::FramebufferHandle fb = fbEntry.fb;
    if (!fb) {
        cmd->close();
        return;
    }
    const ImVec2 clipOff = drawData->DisplayPos;
    const ImVec2 clipScale = drawData->FramebufferScale;

    int globalVtxOffset = 0;
    int globalIdxOffset = 0;
    for (int n = 0; n < drawData->CmdListsCount; ++n) {
        const ImDrawList* cl = drawData->CmdLists[n];
        for (int ci = 0; ci < cl->CmdBuffer.Size; ++ci) {
            const ImDrawCmd& pcmd = cl->CmdBuffer[ci];
            if (pcmd.UserCallback) {
                if (pcmd.UserCallback == ImDrawCallback_ResetRenderState) {
                    continue; // 本后端每条绘制均显式设置全量 GraphicsState
                }
                pcmd.UserCallback(cl, &pcmd);
                continue;
            }
            const int ix0 = std::clamp(static_cast<int>((pcmd.ClipRect.x - clipOff.x) * clipScale.x), 0, clipW);
            const int iy0 = std::clamp(static_cast<int>((pcmd.ClipRect.y - clipOff.y) * clipScale.y), 0, clipH);
            const int ix1 = std::clamp(static_cast<int>((pcmd.ClipRect.z - clipOff.x) * clipScale.x), 0, clipW);
            const int iy1 = std::clamp(static_cast<int>((pcmd.ClipRect.w - clipOff.y) * clipScale.y), 0, clipH);
            if (ix1 <= ix0 || iy1 <= iy0) continue;

            auto* tex = reinterpret_cast<nvrhi::ITexture*>(pcmd.GetTexID());
            if (!tex) tex = m_fontTexture.Get();
            RegisterTexture(tex);
            auto bsIt = m_textureBindingCache.find(tex);
            if (bsIt == m_textureBindingCache.end() || !bsIt->second.bindingSet) continue;
            auto bs = bsIt->second.bindingSet;

            nvrhi::GraphicsState state;
            state.pipeline = m_pipeline;
            state.framebuffer = fb;
            state.bindings = { bs };
            state.vertexBuffers = { { vb, 0, 0 } };
            state.indexBuffer = { ib, sizeof(ImDrawIdx) == 2 ? nvrhi::Format::R16_UINT : nvrhi::Format::R32_UINT, 0 };
            state.viewport.viewports.push_back(nvrhi::Viewport(static_cast<float>(clipW), static_cast<float>(clipH)));
            state.viewport.scissorRects.push_back(nvrhi::Rect(ix0, ix1, iy0, iy1));
            cmd->setGraphicsState(state);

            nvrhi::DrawArguments args;
            args.vertexCount = pcmd.ElemCount;
            args.startIndexLocation = static_cast<std::uint32_t>(pcmd.IdxOffset + globalIdxOffset);
            args.startVertexLocation = static_cast<std::uint32_t>(pcmd.VtxOffset + globalVtxOffset);
            cmd->drawIndexed(args);
        }
        globalVtxOffset += cl->VtxBuffer.Size;
        globalIdxOffset += cl->IdxBuffer.Size;
    }

    cmd->close();
    m_device->executeCommandList(cmd);

    // 帧末回收超过飞行窗口且未再使用的临时纹理绑定与 Framebuffer，彻底杜绝视口 Resize 显存泄漏
    for (auto it = m_textureBindingCache.begin(); it != m_textureBindingCache.end();) {
        if (it->first != m_fontTexture.Get() && (m_frameCounter - it->second.lastUsedFrame) > 3u) {
            it = m_textureBindingCache.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = m_targetFbs.begin(); it != m_targetFbs.end();) {
        if ((m_frameCounter - it->second.lastUsedFrame) > 8u) {
            it = m_targetFbs.erase(it);
        } else {
            ++it;
        }
    }
}

void ImGuiNvrhiBackend::ClearFramebufferCache() {
    m_targetFbs.clear();
}

void ImGuiNvrhiBackend::Shutdown() {
    if (m_device) m_device->waitForIdle();
    if (ImGui::GetCurrentContext() != nullptr) {
        ImGuiIO& io = ImGui::GetIO();
        if (io.Fonts) {
            io.Fonts->SetTexID(0);
        }
    }
    m_targetFbs.clear();
    m_textureBindingCache.clear();
    m_retiredBuffers.clear();
    m_vtxUpload.clear();
    m_idxUpload.clear();
    m_cmdList = nullptr;
    m_indexBuffers.fill(nullptr);
    m_vertexBuffers.fill(nullptr);
    m_vbSizes.fill(0);
    m_ibSizes.fill(0);
    m_constantBuffer = nullptr;
    m_fontTexture = nullptr;
    m_sampler = nullptr;
    m_pipeline = nullptr;
    m_bindingLayout = nullptr;
    m_inputLayout = nullptr;
    m_ps = nullptr;
    m_vs = nullptr;
    m_device = nullptr;
    m_initialized = false;
}

} // namespace vipterra::editor
