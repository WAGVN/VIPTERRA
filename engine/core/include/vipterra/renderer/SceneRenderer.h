#pragma once
/**
 * @file SceneRenderer.h
 * @brief VIPTERRA 生产级 3D 前向 PBR 渲染器
 * @details
 *  每帧完整执行 6 个标准渲染 Pass：
 *   1. Shadow Pass        （2048² D32F 方向光软阴影贴图 + Texel Snapping）
 *   2. Depth-Normal Pass  （视图空间法线 RGBA16F + 硬件深度 D32F）
 *   3. SSAO + Blur Pass   （32 样本半球核 + 随机旋转噪声 + 法线双边滤波）
 *   4. HDR PBR Pass       （Cook-Torrance GGX + IBL + 多光源 + Poisson PCF + 透明排序）
 *   5. Skybox & DebugDraw （环境天空盒 + 网格/碰撞体/3D Gizmo 叠加）
 *   6. Tone Mapping Pass  （ACES / Reinhard / Neutral + 曝光 + Gamma -> RGBA8 LDR）
 */

#include "vipterra/asset/AssetManager.h"
#include "vipterra/ecs/World.h"
#include "vipterra/renderer/DebugDraw.h"
#include "vipterra/renderer/IblBaker.h"
#include "vipterra/renderer/ParticleSystem.h"
#include "vipterra/renderer/RenderSettings.h"
#include "vipterra/rhi/VulkanContext.h"
#include "vipterra/ui/UiCanvas.h"

#include <nvrhi/nvrhi.h>
#include <array>
#include <string>
#include <unordered_map>

namespace vipterra {

class SceneRenderer {
public:
    SceneRenderer() = default;
    ~SceneRenderer();

    SceneRenderer(const SceneRenderer&) = delete;
    SceneRenderer& operator=(const SceneRenderer&) = delete;

    bool Initialize(VulkanContext* context, AssetManager* assets, std::uint32_t width, std::uint32_t height);
    void Shutdown();

    /// 动态调整视口分辨率（自动重建 HDR/LDR/深度/法线/SSAO 全部中间目标）
    bool Resize(std::uint32_t width, std::uint32_t height);

    /// 加载并烘焙指定 Poly Haven HDRI 环境贴图
    bool LoadHdriEnvironment(const std::string& hdriPath);

    /// 执行一帧完整场景渲染，结果写入内部 LDR 纹理 GetOutputTexture()
    void RenderScene(
        World& world,
        const CameraViewOverride* cameraOverride = nullptr,
        DebugDraw* debugDraw = nullptr,
        const ParticleSystem* particles = nullptr,
        UiCanvas* uiCanvas = nullptr
    );

    /// 获取最终色调映射后的 RGBA8 LDR 视口纹理（可直接供编辑器 ImGui::Image 显示或 Blit 到交换链）
    nvrhi::TextureHandle GetOutputTexture() const noexcept { return m_ldrColorTex; }

    /// 获取当前渲染的深度纹理（或 SSAO 纹理，便于调试检验）
    nvrhi::TextureHandle GetSsaoTexture() const noexcept { return m_ssaoBlurTex; }

    /// 将最终渲染结果复制（或全屏绘制）到交换链后备缓冲区
    void CopyToBackBuffer(nvrhi::ITexture* backBuffer);

    /// 使指定网格的 GPU 缓存失效（供体素区块更新或动态网格修改时触发重传）
    void InvalidateMesh(const std::string& key);

    /// 使指定纹理的 GPU 缓存失效（供运行时重绘体素图集或地形权重贴图）
    void InvalidateTexture(const std::string& key);

    /// 清理交换链后备缓冲帧缓存（交换链重建或退出前调用）
    void ClearBackBufferCache();

    /// 将当前渲染输出回读并保存为 PNG
    bool CaptureViewportToPng(const std::string& path);

    /// 读取像素统计（用于单元测试自动化校验明暗分布与对比差异）
    bool ReadbackOutputRGBA8(ImageDataRGBA8& outImage);

    RenderSettings& GetSettings() noexcept { return m_settings; }
    const RenderSettings& GetSettings() const noexcept { return m_settings; }
    const RenderStats& GetStats() const noexcept { return m_stats; }
    const std::string& GetActiveHdriPath() const noexcept { return m_ibl.sourceHdriPath; }
    void SetElapsedTime(double elapsedSeconds) noexcept { m_elapsedTime = static_cast<float>(elapsedSeconds); }

    /// 生成 Vulkan 兼容的右手透视投影矩阵（depth [0,1] 且翻转 Y 以保持 CCW 正面）
    static Mat4 BuildVulkanPerspective(float fovDegrees, float aspect, float nearPlane, float farPlane);
    static Mat4 BuildVulkanOrtho(float left, float right, float bottom, float top, float nearPlane, float farPlane);

private:
    struct GpuMesh {
        nvrhi::BufferHandle vertexBuffer;
        nvrhi::BufferHandle indexBuffer;
        std::uint32_t indexCount = 0;
        AABB bounds;
    };

    bool CreateSamplersAndDefaults();
    bool CreatePipelines();
    bool CreateRenderTargets(std::uint32_t width, std::uint32_t height);
    bool CreateShadowTarget(std::uint32_t resolution);
    bool CreateSsaoKernelAndNoise();
    void InvalidatePassBindingSets();

    struct MaterialTexKey {
        std::array<nvrhi::ITexture*, 5> tex{};
        bool operator==(const MaterialTexKey& other) const noexcept { return tex == other.tex; }
    };
    struct MaterialTexKeyHash {
        std::size_t operator()(const MaterialTexKey& k) const noexcept {
            std::size_t h = 0;
            for (const auto* ptr : k.tex) {
                h ^= std::hash<const void*>{}(ptr) + 0x9e3779b9u + (h << 6) + (h >> 2);
            }
            return h;
        }
    };

    const GpuMesh* GetOrUploadMesh(const std::string& key, PrimitiveMeshType primitive);
    nvrhi::TextureHandle GetOrUploadTexture(const std::string& key, bool srgb, bool isNormalMap = false);

    VulkanContext* m_context = nullptr;
    nvrhi::IDevice* m_device = nullptr;
    AssetManager* m_assets = nullptr;

    RenderSettings m_settings;
    RenderStats m_stats;
    IblBaker m_iblBaker;
    IblResources m_ibl;

    std::uint32_t m_width = 1280;
    std::uint32_t m_height = 720;
    std::uint32_t m_shadowResolution = 2048;

    // 采样器与默认 1x1 占位纹理
    nvrhi::SamplerHandle m_linearClampSampler;
    nvrhi::SamplerHandle m_linearRepeatSampler;
    nvrhi::SamplerHandle m_nearestRepeatSampler;
    nvrhi::SamplerHandle m_shadowSampler;
    nvrhi::TextureHandle m_whiteTex;
    nvrhi::TextureHandle m_flatNormalTex;
    nvrhi::TextureHandle m_blackTex;
    nvrhi::TextureHandle m_ssaoNoiseTex;
    Vec4 m_ssaoKernel[32]{};

    // GPU 资源与持久化描述符集缓存（避免每帧重复分配）
    struct GpuInstanceBuffer {
        nvrhi::BufferHandle buffer;
        std::uint32_t instanceCount = 0;
        std::size_t capacity = 0;
        AABB localBounds;
    };
    std::unordered_map<std::string, GpuMesh> m_meshCache;
    std::unordered_map<std::uint64_t, std::vector<float>> m_morphWeightsCache;
    std::unordered_map<std::uint64_t, GpuInstanceBuffer> m_instanceBufferCache;
    std::unordered_map<std::string, nvrhi::TextureHandle> m_textureCache;
    std::unordered_map<MaterialTexKey, nvrhi::BindingSetHandle, MaterialTexKeyHash> m_objectBsCache;
    std::unordered_map<MaterialTexKey, nvrhi::BindingSetHandle, MaterialTexKeyHash> m_terrainBsCache;
    std::unordered_map<nvrhi::ITexture*, nvrhi::BindingSetHandle> m_particleBsCache;
    std::unordered_map<nvrhi::ITexture*, nvrhi::BindingSetHandle> m_uiBsCache;
    std::unordered_map<nvrhi::ITexture*, nvrhi::FramebufferHandle> m_backBufferFbs;

    nvrhi::CommandListHandle m_renderCmd;
    nvrhi::CommandListHandle m_blitCmd;
    nvrhi::BindingSetHandle m_shadowBs;
    nvrhi::BindingSetHandle m_depthNormalBs;
    nvrhi::BindingSetHandle m_ssaoBs;
    nvrhi::BindingSetHandle m_blurBs;
    nvrhi::BindingSetHandle m_pbrSceneBs;
    nvrhi::BindingSetHandle m_skyboxBs;
    nvrhi::BindingSetHandle m_bloomExtractBs;
    nvrhi::BindingSetHandle m_bloomBlurHBs;
    nvrhi::BindingSetHandle m_bloomBlurVBs;
    nvrhi::BindingSetHandle m_tonemapBs;
    nvrhi::BindingSetHandle m_blitBs;
    nvrhi::BindingSetHandle m_debugBs;

    // 离屏渲染目标
    nvrhi::TextureHandle m_shadowDepthTex;
    nvrhi::FramebufferHandle m_shadowFb;

    nvrhi::TextureHandle m_viewNormalTex;
    nvrhi::TextureHandle m_mainDepthTex;
    nvrhi::FramebufferHandle m_depthNormalFb;

    nvrhi::TextureHandle m_ssaoRawTex;
    nvrhi::TextureHandle m_ssaoBlurTex;
    nvrhi::FramebufferHandle m_ssaoRawFb;
    nvrhi::FramebufferHandle m_ssaoBlurFb;

    nvrhi::TextureHandle m_hdrColorTex;
    nvrhi::FramebufferHandle m_hdrFb;

    std::uint32_t m_bloomWidth = 1;
    std::uint32_t m_bloomHeight = 1;
    nvrhi::TextureHandle m_bloomTexA;
    nvrhi::TextureHandle m_bloomTexB;
    nvrhi::FramebufferHandle m_bloomFbA;
    nvrhi::FramebufferHandle m_bloomFbB;

    nvrhi::TextureHandle m_ldrColorTex;
    nvrhi::FramebufferHandle m_ldrFb;

    // 顶点布局与管线状态对象
    nvrhi::InputLayoutHandle m_meshInputLayout;
    nvrhi::InputLayoutHandle m_instancedInputLayout;
    nvrhi::InputLayoutHandle m_posOnlyInputLayout;
    nvrhi::InputLayoutHandle m_debugInputLayout;
    nvrhi::InputLayoutHandle m_particleInputLayout;
    nvrhi::InputLayoutHandle m_uiInputLayout;

    nvrhi::BindingLayoutHandle m_shadowLayout;
    nvrhi::GraphicsPipelineHandle m_shadowPipeline;
    nvrhi::GraphicsPipelineHandle m_instancedShadowPipeline;

    nvrhi::BindingLayoutHandle m_depthNormalLayout;
    nvrhi::GraphicsPipelineHandle m_depthNormalPipeline;
    nvrhi::GraphicsPipelineHandle m_instancedDepthNormalPipeline;

    nvrhi::BindingLayoutHandle m_ssaoLayout;
    nvrhi::GraphicsPipelineHandle m_ssaoPipeline;

    nvrhi::BindingLayoutHandle m_ssaoBlurLayout;
    nvrhi::GraphicsPipelineHandle m_ssaoBlurPipeline;

    nvrhi::BindingLayoutHandle m_pbrSceneLayout;
    nvrhi::BindingLayoutHandle m_pbrObjectLayout;
    nvrhi::BindingLayoutHandle m_terrainObjectLayout;
    nvrhi::GraphicsPipelineHandle m_pbrOpaquePipeline;
    nvrhi::GraphicsPipelineHandle m_pbrBlendPipeline;
    nvrhi::GraphicsPipelineHandle m_pbrDoubleSidedPipeline;
    nvrhi::GraphicsPipelineHandle m_outlinePipeline;
    nvrhi::GraphicsPipelineHandle m_instancedPbrOpaquePipeline;
    nvrhi::GraphicsPipelineHandle m_instancedPbrDoubleSidedPipeline;
    nvrhi::GraphicsPipelineHandle m_instancedPbrBlendPipeline;
    nvrhi::GraphicsPipelineHandle m_terrainPipeline;

    nvrhi::BindingLayoutHandle m_skyboxLayout;
    nvrhi::GraphicsPipelineHandle m_skyboxPipeline;
    GpuMesh m_skyboxCube;

    nvrhi::BindingLayoutHandle m_bloomLayout;
    nvrhi::GraphicsPipelineHandle m_bloomPipeline;

    nvrhi::BindingLayoutHandle m_tonemapLayout;
    nvrhi::GraphicsPipelineHandle m_tonemapPipeline;
    nvrhi::BindingLayoutHandle m_blitLayout;
    nvrhi::GraphicsPipelineHandle m_blitPipeline;
    nvrhi::Format m_blitCachedFormat = nvrhi::Format::UNKNOWN;
    nvrhi::ShaderHandle m_fullscreenVS;
    nvrhi::ShaderHandle m_blitPS;

    nvrhi::BindingLayoutHandle m_particleLayout;
    nvrhi::GraphicsPipelineHandle m_particleAlphaPipeline;
    nvrhi::GraphicsPipelineHandle m_particleAddPipeline;

    nvrhi::BindingLayoutHandle m_uiLayout;
    nvrhi::GraphicsPipelineHandle m_uiPipeline;

    nvrhi::BindingLayoutHandle m_debugLayout;
    nvrhi::GraphicsPipelineHandle m_debugDepthPipeline;
    nvrhi::GraphicsPipelineHandle m_debugOverlayPipeline;

    // 常量缓冲区（持久化 volatile UBO，避免单帧反复创建缓冲）
    nvrhi::BufferHandle m_shadowUbo;
    nvrhi::BufferHandle m_depthNormalUbo;
    nvrhi::BufferHandle m_objectUbo;
    nvrhi::BufferHandle m_terrainUbo;
    nvrhi::BufferHandle m_boneUbo;
    nvrhi::BufferHandle m_sceneUbo;
    nvrhi::BufferHandle m_ssaoUbo;
    nvrhi::BufferHandle m_blurUbo;
    nvrhi::BufferHandle m_skyboxUbo;
    nvrhi::BufferHandle m_bloomUbo;
    nvrhi::BufferHandle m_tonemapUbo;
    nvrhi::BufferHandle m_particleUbo;
    nvrhi::BufferHandle m_uiUbo;
    nvrhi::BufferHandle m_debugUbo;
    nvrhi::BufferHandle m_debugVertexBuffer;
    std::size_t m_debugVertexCapacity = 0;
    nvrhi::BufferHandle m_particleVertexBuffer;
    std::size_t m_particleVertexCapacity = 0;
    nvrhi::BufferHandle m_uiVertexBuffer;
    std::size_t m_uiVertexCapacity = 0;

    float m_elapsedTime = 0.0f;
    bool m_initialized = false;
};

} // namespace vipterra
