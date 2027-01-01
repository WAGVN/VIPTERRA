#pragma once
/**
 * @file SceneRenderer.h
 * @brief VIPTERRA 生产级 3D 前向 PBR 渲染器
 * @details
 *  性能优化架构：
 *   1. 44 字节紧凑 GPU 顶点格式（RGB32 pos + RGBA16_SNORM normal + RG32 uv + RGBA8 TBN/Skin/Color）
 *   2. ObjectSSBO + BoneSSBO + 16 字节 PushConstants，消除单物件逐帧 UBO 重写与描述符切换
 *   3. 4 层 Texture2DArray CSM 级联阴影 + Hardware Compare PCF + 远景级联跳帧缓存
 *   4. 紧凑渲染目标（R10G10B10A2 法线 / R8 SSAO / R11G11B10 HDR）按需懒分配 + RenderScale + CAS 锐化
 *   5. 自动静态合批实例化（>= 4 个同材质静态网格）+ TerrainPatch 视锥裁剪 + 多光源视锥 Top-16 优先裁剪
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
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace vipterra {

struct VtexAsset;

class SceneRenderer {
public:
    SceneRenderer() = default;
    ~SceneRenderer();

    SceneRenderer(const SceneRenderer&) = delete;
    SceneRenderer& operator=(const SceneRenderer&) = delete;

    bool Initialize(VulkanContext* context, AssetManager* assets, std::uint32_t width, std::uint32_t height);
    void Shutdown();

    /// 动态调整视口输出分辨率（自动重建 LDR 与按比例缩放的场景中间渲染目标）
    bool Resize(std::uint32_t width, std::uint32_t height);

    /// 加载并烘焙指定 Poly Haven HDRI 环境贴图
    bool LoadHdriEnvironment(const std::string& hdriPath);

    /// 执行一帧完整场景渲染；若传入 directBackBuffer，Tonemap 与 2D HUD 直出到交换链并免除 Blit
    void RenderScene(
        World& world,
        const CameraViewOverride* cameraOverride = nullptr,
        DebugDraw* debugDraw = nullptr,
        const ParticleSystem* particles = nullptr,
        UiCanvas* uiCanvas = nullptr,
        bool updateTransforms = true,
        nvrhi::ITexture* directBackBuffer = nullptr
    );

    /// 获取最终色调映射后的 RGBA8 LDR 视口纹理（可直接供编辑器 ImGui::Image 显示或 Blit 到交换链）
    nvrhi::TextureHandle GetOutputTexture() const noexcept { return m_ldrColorTex; }

    /// 获取当前渲染的 SSAO 纹理（SSAO 关闭时返回 1x1 白色占位纹理）
    nvrhi::TextureHandle GetSsaoTexture() const noexcept { return m_ssaoBlurTex ? m_ssaoBlurTex : m_whiteTex; }

    /// 将最终渲染结果复制（或全屏绘制）到交换链后备缓冲区
    void CopyToBackBuffer(nvrhi::ITexture* backBuffer);

    /// 使指定网格的 GPU 缓存失效（供体素区块更新或动态网格修改时触发重传）
    void InvalidateMesh(const std::string& key);

    /// 使指定纹理的 GPU 缓存失效（供运行时重绘体素图集或地形权重贴图）
    void InvalidateTexture(const std::string& key);

    /// 使 CSM 级联阴影缓存失效（切换场景/移动大世界原点/更改投影时调用）
    void InvalidateShadowCascades();
    void OnWorldOriginShifted(const Vec3& shiftDelta, const glm::dvec3& totalOriginOffset);

    /// 上报完整上一帧墙钟耗时（含模拟/脚本/流式），驱动动态分辨率滞回缩放
    void NotifyFrameTimeMs(float wallFrameMs) noexcept;

    /// 原地更新同尺寸 RGBA8 纹理像素内容（尺寸与格式一致时不重建纹理与 BindingSet）
    void UpdateTextureInPlace(const std::string& key, const ImageDataRGBA8& img, bool hwSrgb);

    /// 上传已烘焙的 .vtex BC1/BC5/BC7 块压缩纹理（支持按需 Mip 切片）
    bool UploadVtexTexture(const std::string& key, const VtexAsset& vtex);

    /// 原地更新单通道 R8_UNORM 字体字形图集纹理（节省 75% 显存与上传带宽）
    void UpdateAlpha8TextureInPlace(
        const std::string& key,
        int width,
        int height,
        const std::uint8_t* alphaPixels
    );

    /// 清空纹理与网格缓存后查询当前渲染输出是否直出到交换链（供 EngineApp 协调信号量）
    bool WasDirectBackBufferPresented() const noexcept { return m_lastFrameUsedDirectBackBuffer; }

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

    /// 显存预算与缓存统计（用于流式卸载与自动化测试验证）
    void SetTextureMemoryBudgetBytes(std::size_t bytes) noexcept { m_maxTextureBytes = bytes; }
    void SetMaxCachedTextures(std::size_t count) noexcept { m_maxTextureCount = count; }
    void SetMeshMemoryBudgetBytes(std::size_t bytes) noexcept { m_maxMeshBytes = bytes; }
    std::size_t GetCachedMeshCount() const noexcept { return m_meshCache.size(); }
    std::size_t GetCachedMorphMeshCount() const noexcept { return m_morphMeshCache.size(); }
    std::size_t GetCachedInstanceBufferCount() const noexcept { return m_instanceBufferCache.size(); }
    std::size_t GetCachedTextureCount() const noexcept { return m_textureCache.size(); }
    std::size_t GetTotalTextureBytes() const noexcept { return m_totalTextureBytes; }
    std::size_t GetTotalMeshBytes() const noexcept { return m_totalMeshBytes; }

    /// 生成 Vulkan 兼容的右手透视投影矩阵与正交投影矩阵
    static Mat4 BuildVulkanPerspective(float fovDegrees, float aspect, float nearPlane, float farPlane);
    static Mat4 BuildVulkanOrtho(float left, float right, float bottom, float top, float nearPlane, float farPlane);

private:
    /// GPU 紧凑 PBR 顶点布局（44 字节，相比 80 字节 CPU 顶点降低 45% 显存与带宽）
    struct GpuVertex {
        float position[3];
        std::int16_t normal[4];  // RGBA16_SNORM
        float texCoord[2];
        std::int8_t tangent[4];  // RGBA8_SNORM
        std::uint8_t joints[4];  // RGBA8_UINT
        std::uint8_t weights[4]; // RGBA8_UNORM
        std::uint8_t color[4];   // RGBA8_UNORM
    };
    static_assert(sizeof(GpuVertex) == 44, "GpuVertex must be exactly 44 bytes");

    /// GPU 逐物件参数块（256 字节 std430，由 ObjectSSBO[pc.x] 读取）
    struct ObjectGpuData {
        Mat4 model{1.0f};
        Vec4 baseColorFactor{1.0f};
        Vec4 materialParams{0.0f, 0.5f, 1.0f, 1.0f};
        Vec4 emissiveAlpha{0.0f, 0.0f, 0.0f, 0.5f};
        Vec4 texFlags{0.0f};
        Vec4 extraFlags{0.0f};
        Vec4 uvTransform{1.0f, 1.0f, 0.0f, 0.0f};
        Vec4 styleParams{0.0f};
        Vec4 toonShadowParams{0.58f, 0.52f, 0.66f, 1.8f};
        Vec4 rimParams{1.0f, 0.96f, 0.90f, 3.5f};
        Vec4 waterRimExtra{0.45f, 1.0f, 1.0f, 0.0f};
        Vec4 outlineColor{0.12f, 0.09f, 0.14f, 1.0f};
        Vec4 voxelFlags{0.0f};
    };
    static_assert(sizeof(ObjectGpuData) == 256, "ObjectGpuData must match GLSL std430 256 bytes");

    struct InstanceGpuData {
        Mat4 model{1.0f};
        Vec4 color{1.0f};
    };
    static_assert(sizeof(InstanceGpuData) == 80, "InstanceGpuData must be 80 bytes");

    struct DrawPushConstants {
        std::uint32_t objectIdx = 0;
        std::uint32_t boneBase = 0xFFFFFFFFu; // 0xFFFFFFFF 表示无骨骼蒙皮
        std::uint32_t cascadeIdx = 0;
        std::uint32_t flags = 0;
    };
    static_assert(sizeof(DrawPushConstants) == 16, "DrawPushConstants must be 16 bytes");

    struct GpuMesh {
        nvrhi::BufferHandle vertexBuffer;
        nvrhi::BufferHandle indexBuffer;
        std::uint32_t indexCount = 0;
        std::uint32_t vertexCount = 0;
        std::uint64_t cpuRevision = 0;
        std::size_t approxBytes = 0;
        std::uint64_t lastUsedFrame = 0;
        AABB bounds;
        std::vector<AABB> boneLocalBounds;
    };

    struct MaterialTexKey {
        nvrhi::ISampler* sampler = nullptr;
        std::array<nvrhi::ITexture*, 5> tex{};
        bool operator==(const MaterialTexKey& other) const noexcept {
            return sampler == other.sampler && tex == other.tex;
        }
    };
    struct MaterialTexKeyHash {
        std::size_t operator()(const MaterialTexKey& k) const noexcept {
            std::size_t h = std::hash<const void*>{}(k.sampler);
            for (const auto* ptr : k.tex) {
                h ^= std::hash<const void*>{}(ptr) + 0x9e3779b9u + (h << 6) + (h >> 2);
            }
            return h;
        }
    };

    struct TextureCacheKey {
        std::string key;
        bool hwSrgb = true;
        bool generateMips = true;
        bool operator==(const TextureCacheKey& o) const noexcept {
            return hwSrgb == o.hwSrgb && generateMips == o.generateMips && key == o.key;
        }
    };
    struct TextureCacheKeyHash {
        std::size_t operator()(const TextureCacheKey& k) const noexcept {
            const std::size_t flags = (k.hwSrgb ? 1u : 0u) | (k.generateMips ? 2u : 0u);
            return std::hash<std::string>{}(k.key) ^ (flags * 0x9e3779b97f4a7c15ULL);
        }
    };
    struct CachedTextureEntry {
        nvrhi::TextureHandle texture;
        nvrhi::Format format = nvrhi::Format::UNKNOWN;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::size_t approxBytes = 0;
        std::uint64_t lastUsedFrame = 0;
    };

    /// POD 轻量化单物件绘制条目（复用跨帧容器）
    struct DrawItem {
        const GpuMesh* mesh = nullptr;
        MaterialTexKey matKey{};
        std::uint32_t objectIdx = 0;
        std::uint32_t boneBase = 0xFFFFFFFFu;
        std::uint32_t boneCount = 0;
        std::uint8_t shadingModel = 0; // 0=PBR, 1=Toon, 2=Unlit, 3=Water
        std::uint8_t bucket = 0;       // 0=Opaque, 1=DoubleSided, 2=Blend
        bool castShadows = true;
        bool hasOutline = false;
        bool voxelDynamic = false;
        bool isMorph = false;
        bool isAlphaMask = false;
        bool conservativeOccluder = false;
        bool inMainView = true;
        float camDistSq = 0.0f;
        Vec3 worldCenter{0.0f};
        float worldRadius = 1.0f;
        AABB worldBounds;
    };

    struct InstancedDrawItem {
        const GpuMesh* mesh = nullptr;
        nvrhi::IBuffer* instanceBuffer = nullptr;
        std::uint32_t firstInstance = 0;
        std::uint32_t instanceCount = 0;
        MaterialTexKey matKey{};
        std::uint32_t objectIdx = 0;
        std::uint8_t shadingModel = 0;
        std::uint8_t bucket = 0;
        bool castShadows = false;
        bool isAlphaMask = false;
        bool isAutoInstanced = false;
        AABB worldBounds;
    };

    struct TerrainObjUboData {
        Mat4 model{1.0f};
        Mat4 normalMat{1.0f};
        Vec4 layerUvScales{24.0f};
        Vec4 layerRoughness{0.85f};
        Vec4 flags{0.0f, 1.0f, 0.0f, 0.0f};
    };

    struct TerrainDrawItem {
        const GpuMesh* mesh = nullptr;
        const TerrainComponent* component = nullptr;
        std::uint32_t objectIdx = 0;
        Mat4 worldMatrix{1.0f};
        TerrainObjUboData uboData;
        MaterialTexKey matKey{};
        bool castShadows = true;
        AABB worldBounds;
    };

    bool CreateSamplersAndDefaults();
    bool CreatePipelines();
    bool CreateOutputTargets(std::uint32_t width, std::uint32_t height);
    bool CreateSceneTargets(std::uint32_t width, std::uint32_t height);
    bool EnsureSsaoTargets();
    bool EnsureBloomTargets();
    bool CreateShadowTarget(std::uint32_t resolution);
    bool CreateSsaoKernelAndNoise();

    nvrhi::GraphicsPipelineHandle GetOrCreatePbrPipeline(int shadingModel, int bucket, bool instanced);
    bool EnsureOutlinePipeline();
    bool EnsureTerrainPipeline();
    bool EnsureSsaoPipelines();
    bool EnsureBloomPipeline();
    bool EnsureClusterCullPipeline(std::size_t ringSlot);
    bool EnsureTaaPipeline();
    bool EnsureIndirectArgsBuffer(std::size_t ringSlot, std::size_t requiredDraws);

    void InvalidatePassBindingSets();
    void EnsureUploadCmdOpen();
    void FlushUploadCmd();
    void RetireGpuMesh(GpuMesh& gpu);
    void RetireBindingSetsForCacheReset();
    void RetireBindingSetsUsingTexture(nvrhi::ITexture* tex);
    void FlushRetiredResources(bool forceAll = false);
    void EvictTexturesIfNeeded();
    void EvictUnusedGpuResources(const World& world);

    bool EnsureObjectSsboCapacity(std::size_t ringSlot, std::size_t requiredCount);
    bool EnsureBoneSsboCapacity(std::size_t ringSlot, std::size_t requiredCount);
    bool EnsureAutoInstanceBufferCapacity(std::size_t ringSlot, std::size_t requiredCount);

    const GpuMesh* GetOrUploadMesh(const std::string& key, PrimitiveMeshType primitive);
    const GpuMesh* GetOrUploadMorphedMesh(
        const std::string& cacheKey,
        const MeshData& cpuMesh,
        const std::vector<float>& weights
    );
    nvrhi::TextureHandle GetOrUploadTexture(
        const std::string& key,
        bool hwSrgb,
        bool isNormalMap = false,
        bool generateMips = true
    );
    nvrhi::TextureHandle GetOrUploadTextureEx(
        const std::string& key,
        bool hwSrgb,
        bool isNormalMap,
        bool generateMips,
        std::uint64_t** outFrameStamp
    );
    nvrhi::BindingSetHandle GetOrCreateMaterialBindingSet(const MaterialTexKey& key);
    nvrhi::BindingSetHandle GetOrCreateTerrainBindingSet(const MaterialTexKey& key);

    VulkanContext* m_context = nullptr;
    nvrhi::IDevice* m_device = nullptr;
    AssetManager* m_assets = nullptr;

    RenderSettings m_settings;
    RenderStats m_stats;
    IblBaker m_iblBaker;
    IblResources m_ibl;

    // 原生输出分辨率与 3D 场景内部缩放分辨率分离
    std::uint32_t m_outputWidth = 1280;
    std::uint32_t m_outputHeight = 720;
    std::uint32_t m_sceneWidth = 1280;
    std::uint32_t m_sceneHeight = 720;
    std::uint32_t m_ssaoWidth = 640;
    std::uint32_t m_ssaoHeight = 360;
    bool m_ssaoCachedHalfRes = true;
    std::uint32_t m_shadowResolution = 2048;
    std::uint32_t m_shadowLayerResolution = 1024;
    float m_effectiveRenderScale = 1.0f;
    float m_smoothedFrameMs = 16.67f;
    float m_lastWallFrameMs = 16.67f;
    float m_smoothedWallFrameMs = 16.67f;
    bool m_hasWallFrameSample = false;
    std::uint32_t m_dynResDwellFrames = 8u;
    std::uint32_t m_totalDynamicResRebuilds = 0u;

    nvrhi::Format m_hdrFormat = nvrhi::Format::RGBA16_FLOAT;
    nvrhi::Format m_normalFormat = nvrhi::Format::R10G10B10A2_UNORM;
    nvrhi::Format m_ssaoFormat = nvrhi::Format::R8_UNORM;

    // 采样器与默认 1x1 占位纹理
    nvrhi::SamplerHandle m_linearClampSampler;
    nvrhi::SamplerHandle m_linearRepeatSampler;
    nvrhi::SamplerHandle m_nearestClampSampler;
    nvrhi::SamplerHandle m_nearestRepeatSampler;
    nvrhi::SamplerHandle m_shadowSampler;
    nvrhi::TextureHandle m_whiteTex;
    nvrhi::TextureHandle m_flatNormalTex;
    nvrhi::TextureHandle m_blackTex;
    nvrhi::TextureHandle m_ssaoNoiseTex;
    Vec4 m_ssaoKernel[32]{};

    struct GpuInstanceBuffer {
        nvrhi::BufferHandle buffer;
        std::uint32_t instanceCount = 0;
        std::size_t capacity = 0;
        std::uint64_t lastUsedFrame = 0;
        AABB localBounds;
    };
    struct RetiredBuffer {
        std::uint64_t retireFrame = 0;
        nvrhi::BufferHandle handle;
    };
    struct RetiredTexture {
        std::uint64_t retireFrame = 0;
        nvrhi::TextureHandle handle;
    };
    struct RetiredBindingSet {
        std::uint64_t retireFrame = 0;
        nvrhi::BindingSetHandle handle;
    };

    struct MorphMeshCacheEntry {
        GpuMesh mesh;
        std::uint64_t sourceRevision = 0;
        std::size_t approxBytes = 0;
        std::uint64_t lastUsedFrame = 0;
        std::vector<float> lastWeights;
    };

    std::unordered_map<std::string, GpuMesh> m_meshCache;
    std::unordered_map<std::string, MorphMeshCacheEntry> m_morphMeshCache;
    std::unordered_map<std::uint64_t, GpuInstanceBuffer> m_instanceBufferCache;
    std::unordered_map<TextureCacheKey, CachedTextureEntry, TextureCacheKeyHash> m_textureCache;
    std::size_t m_totalTextureBytes = 0;
    std::size_t m_totalMeshBytes = 0;
    std::size_t m_maxTextureCount = 512u;
    std::size_t m_maxTextureBytes = 512ull * 1024ull * 1024ull;
    std::size_t m_maxMeshBytes = 512ull * 1024ull * 1024ull;
    std::unordered_map<MaterialTexKey, nvrhi::BindingSetHandle, MaterialTexKeyHash> m_objectBsCache;
    std::unordered_map<MaterialTexKey, nvrhi::BindingSetHandle, MaterialTexKeyHash> m_terrainBsCache;
    std::unordered_map<nvrhi::ITexture*, nvrhi::BindingSetHandle> m_particleBsCache;
    std::unordered_map<nvrhi::ITexture*, nvrhi::BindingSetHandle> m_uiBsCache;
    std::unordered_map<nvrhi::ITexture*, nvrhi::FramebufferHandle> m_backBufferFbs;

    std::vector<RetiredBuffer> m_retiredBuffers;
    std::vector<RetiredTexture> m_retiredTextures;
    std::vector<RetiredBindingSet> m_retiredBindingSets;
    std::uint64_t m_renderFrameIndex = 0;
    std::uint32_t m_pendingExternalGpuUploads = 0;

    // 级联 2/3 远景跳帧缓存状态
    std::array<Mat4, 4> m_cachedCascadeViewProj{Mat4(1.0f), Mat4(1.0f), Mat4(1.0f), Mat4(1.0f)};
    std::array<Vec3, 4> m_cachedShadowCamPos{};
    std::array<Vec3, 4> m_cachedShadowCamFwd{};
    std::array<Vec3, 4> m_cachedShadowCamUp{};
    std::array<std::uint64_t, 4> m_shadowCascadeLastRenderFrame{};
    std::array<std::uint64_t, 4> m_cachedCascadeCasterHash{};
    std::array<bool, 4> m_shadowCascadeValid{};
    Vec3 m_cachedShadowLightDir{0.0f, -1.0f, 0.0f};
    Mat4 m_cachedShadowProj{1.0f};
    Vec4 m_cachedCsmSplits{0.0f};
    int m_cachedCsmCascadeCount = 0;
    float m_cachedShadowBias = -1.0f;
    float m_cachedShadowOrthoSize = -1.0f;
    const World* m_cachedShadowWorldPtr = nullptr;

    struct AutoInstCandidate {
        const GpuMesh* mesh = nullptr;
        MaterialTexKey matKey{};
        std::uint64_t matHash = 0;
        std::uint8_t shadingModel = 0;
        std::uint8_t bucket = 0;
        bool castShadows = true;
        bool isAlphaMask = false;
        bool conservativeOccluder = false;
        float camDistSq = 0.0f;
        std::uint64_t entityPacked = 0;
        Mat4 worldMatrix{1.0f};
        AABB worldBounds;
        ObjectGpuData matTemplate{};
    };

    struct PersistentAutoBatchKey {
        const GpuMesh* mesh = nullptr;
        std::uint8_t shadingModel = 0;
        std::uint8_t bucket = 0;
        bool castShadows = true;
        MaterialTexKey matKey{};
        std::uint64_t matHash = 0;
        bool operator==(const PersistentAutoBatchKey& o) const noexcept {
            return mesh == o.mesh && shadingModel == o.shadingModel && bucket == o.bucket &&
                   castShadows == o.castShadows && matKey == o.matKey && matHash == o.matHash;
        }
    };
    struct PersistentAutoBatchKeyHash {
        std::size_t operator()(const PersistentAutoBatchKey& k) const noexcept {
            std::size_t h = std::hash<const void*>{}(k.mesh);
            h ^= (static_cast<std::size_t>(k.shadingModel) << 8) ^
                 (static_cast<std::size_t>(k.bucket) << 16) ^
                 (static_cast<std::size_t>(k.castShadows) << 24);
            h ^= MaterialTexKeyHash{}(k.matKey) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
            h ^= std::hash<std::uint64_t>{}(k.matHash) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
            return h;
        }
    };
    struct PersistentAutoBatchEntry {
        nvrhi::BufferHandle buffer;
        std::size_t capacity = 0;
        std::uint32_t uploadedCount = 0;
        std::uint64_t uploadedHash = 0;
        std::uint64_t lastUsedFrame = 0;
        std::uint64_t resourceEpoch = 0;
    };

    struct EntityRenderCacheEntry {
        std::uint32_t entityGen = 0;
        const World* worldPtr = nullptr;
        std::uint64_t assetGen = 0;
        std::uint64_t resourceEpoch = 0;
        std::uint64_t meshPathHash = 0;
        PrimitiveMeshType primitive = PrimitiveMeshType::None;
        std::uint64_t matHash = 0;
        bool receiveShadows = true;
        const GpuMesh* mesh = nullptr;
        MaterialTexKey matKey{};
        ObjectGpuData matTemplate{};
        std::array<std::uint64_t*, 5> texFrameStamps{};
    };

    // 可复用每帧收集容器（稳态零堆分配）
    std::vector<GpuVertex> m_vertexPackScratch;
    std::vector<ObjectGpuData> m_frameObjects;
    std::vector<Mat4> m_frameBones;
    std::unordered_map<std::uint64_t, std::uint32_t> m_frameAnimBoneBase;
    std::vector<InstanceGpuData> m_frameAutoInstances;
    std::vector<DrawItem> m_opaqueDraws;
    std::vector<DrawItem> m_blendDraws;
    std::vector<AutoInstCandidate> m_autoInstCandidates;
    std::vector<InstancedDrawItem> m_instancedDraws;
    std::vector<TerrainDrawItem> m_terrainDraws;
    std::vector<ParticleVertex> m_frameParticleVerts;
    std::vector<ParticleDrawRange> m_frameParticleRanges;

    static constexpr std::size_t kFrameRingCount = VulkanContext::kMaxFramesInFlight;

    std::uint64_t m_resourceCacheEpoch = 1;
    std::vector<EntityRenderCacheEntry> m_entityRenderCache;
    std::unordered_map<PersistentAutoBatchKey, PersistentAutoBatchEntry, PersistentAutoBatchKeyHash> m_persistentAutoBatches;
    std::array<std::uint64_t, kFrameRingCount> m_lastObjectSsboHash{};
    std::array<std::size_t, kFrameRingCount> m_lastObjectSsboCount{};
    std::array<std::uint64_t, kFrameRingCount> m_lastBoneSsboHash{};
    std::array<std::size_t, kFrameRingCount> m_lastBoneSsboCount{};

    struct GpuTimerFrame {
        nvrhi::TimerQueryHandle total;
        nvrhi::TimerQueryHandle shadow;
        nvrhi::TimerQueryHandle depth;
        nvrhi::TimerQueryHandle ssao;
        nvrhi::TimerQueryHandle mainPbr;
        nvrhi::TimerQueryHandle post;
        nvrhi::TimerQueryHandle ui;
        bool active = false;
    };
    struct GpuTimingsMs {
        float total = 0.0f;
        float shadow = 0.0f;
        float depth = 0.0f;
        float ssao = 0.0f;
        float mainPbr = 0.0f;
        float post = 0.0f;
        float ui = 0.0f;
    };
    std::array<GpuTimerFrame, kFrameRingCount> m_gpuTimerRing;
    GpuTimingsMs m_lastGpuTimings;

    nvrhi::CommandListHandle m_uploadCmd;
    bool m_uploadCmdOpen = false;
    bool m_recordingMainCmd = false;
    nvrhi::CommandListHandle m_renderCmd;
    nvrhi::CommandListHandle m_blitCmd;
    std::array<nvrhi::BindingSetHandle, kFrameRingCount> m_shadowBs;
    std::array<nvrhi::BindingSetHandle, kFrameRingCount> m_depthNormalBs;
    nvrhi::BindingSetHandle m_ssaoBs;
    nvrhi::BindingSetHandle m_blurBs;
    std::array<nvrhi::BindingSetHandle, kFrameRingCount> m_pbrSceneBs;
    nvrhi::BindingSetHandle m_skyboxBs;
    nvrhi::BindingSetHandle m_bloomExtractBs;
    nvrhi::BindingSetHandle m_bloomBlurHBs;
    nvrhi::BindingSetHandle m_bloomBlurVBs;
    nvrhi::BindingSetHandle m_tonemapBs;
    nvrhi::BindingSetHandle m_blitBs;
    nvrhi::BindingSetHandle m_debugBs;

    // 离屏渲染目标
    nvrhi::TextureHandle m_shadowDepthTex;
    std::array<nvrhi::FramebufferHandle, 4> m_shadowCascadeFbs;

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
    nvrhi::GraphicsPipelineHandle m_shadowDoubleSidedPipeline;
    nvrhi::GraphicsPipelineHandle m_instancedShadowPipeline;
    nvrhi::GraphicsPipelineHandle m_instancedShadowDoubleSidedPipeline;
    nvrhi::ShaderHandle m_shadowVS;
    nvrhi::ShaderHandle m_shadowPS;
    nvrhi::ShaderHandle m_instancedShadowVS;

    nvrhi::BindingLayoutHandle m_depthNormalLayout;
    nvrhi::GraphicsPipelineHandle m_depthNormalPipeline;
    nvrhi::GraphicsPipelineHandle m_depthNormalDoubleSidedPipeline;
    nvrhi::GraphicsPipelineHandle m_instancedDepthNormalPipeline;
    nvrhi::GraphicsPipelineHandle m_instancedDepthNormalDoubleSidedPipeline;
    nvrhi::ShaderHandle m_depthNormalVS;
    nvrhi::ShaderHandle m_depthNormalPS;
    nvrhi::ShaderHandle m_instancedDepthNormalVS;

    nvrhi::BindingLayoutHandle m_ssaoLayout;
    nvrhi::GraphicsPipelineHandle m_ssaoPipeline;

    nvrhi::BindingLayoutHandle m_ssaoBlurLayout;
    nvrhi::GraphicsPipelineHandle m_ssaoBlurPipeline;

    nvrhi::BindingLayoutHandle m_pbrSceneLayout;
    nvrhi::BindingLayoutHandle m_pbrObjectLayout;
    nvrhi::BindingLayoutHandle m_terrainObjectLayout;

    nvrhi::ShaderHandle m_pbrVS;
    nvrhi::ShaderHandle m_instancedPbrVS;
    std::array<nvrhi::ShaderHandle, 4> m_pbrFragShaders;
    // [shadingModel 0..3][bucket 0=Opaque, 1=DoubleSided, 2=Blend]
    std::array<std::array<nvrhi::GraphicsPipelineHandle, 3>, 4> m_pbrPipelines;
    std::array<std::array<nvrhi::GraphicsPipelineHandle, 3>, 4> m_instancedPbrPipelines;
    nvrhi::GraphicsPipelineHandle m_outlinePipeline;
    nvrhi::GraphicsPipelineHandle m_terrainPipeline;

    nvrhi::BindingLayoutHandle m_skyboxLayout;
    nvrhi::GraphicsPipelineHandle m_skyboxPipeline;
    GpuMesh m_skyboxCube;

    nvrhi::BindingLayoutHandle m_bloomLayout;
    nvrhi::GraphicsPipelineHandle m_bloomPipeline;

    nvrhi::BindingLayoutHandle m_tonemapLayout;
    nvrhi::GraphicsPipelineHandle m_tonemapPipeline;
    nvrhi::GraphicsPipelineHandle m_directTonemapPipeline;
    nvrhi::BindingLayoutHandle m_blitLayout;
    nvrhi::GraphicsPipelineHandle m_blitPipeline;
    nvrhi::Format m_blitCachedFormat = nvrhi::Format::UNKNOWN;
    nvrhi::Format m_directTargetFormat = nvrhi::Format::UNKNOWN;
    nvrhi::ShaderHandle m_fullscreenVS;
    nvrhi::ShaderHandle m_tonemapPS;
    nvrhi::ShaderHandle m_blitPS;

    nvrhi::BindingLayoutHandle m_particleLayout;
    nvrhi::GraphicsPipelineHandle m_particleAlphaPipeline;
    nvrhi::GraphicsPipelineHandle m_particleAddPipeline;

    nvrhi::BindingLayoutHandle m_uiLayout;
    nvrhi::GraphicsPipelineHandle m_uiPipeline;
    nvrhi::GraphicsPipelineHandle m_directUiPipeline;
    nvrhi::ShaderHandle m_uiVS;
    nvrhi::ShaderHandle m_uiPS;

    nvrhi::BindingLayoutHandle m_debugLayout;
    nvrhi::GraphicsPipelineHandle m_debugDepthPipeline;
    nvrhi::GraphicsPipelineHandle m_debugOverlayPipeline;

    // 常量缓冲区与可扩容 GPU SSBO / 动态实例与瞬态顶点缓冲
    nvrhi::BufferHandle m_shadowUbo;
    nvrhi::BufferHandle m_depthNormalUbo;
    nvrhi::BufferHandle m_terrainUbo;
    nvrhi::BufferHandle m_sceneUbo;
    nvrhi::BufferHandle m_ssaoUbo;
    nvrhi::BufferHandle m_blurUbo;
    nvrhi::BufferHandle m_skyboxUbo;
    nvrhi::BufferHandle m_bloomUbo;
    nvrhi::BufferHandle m_tonemapUbo;
    nvrhi::BufferHandle m_particleUbo;
    nvrhi::BufferHandle m_uiUbo;
    nvrhi::BufferHandle m_debugUbo;

    std::array<nvrhi::BufferHandle, kFrameRingCount> m_objectSsbo;
    std::array<std::size_t, kFrameRingCount> m_objectSsboCapacity{};
    std::array<nvrhi::BufferHandle, kFrameRingCount> m_boneSsbo;
    std::array<std::size_t, kFrameRingCount> m_boneSsboCapacity{};
    std::array<nvrhi::BufferHandle, kFrameRingCount> m_autoInstanceBuffer;
    std::array<std::size_t, kFrameRingCount> m_autoInstanceCapacity{};

    std::array<nvrhi::BufferHandle, kFrameRingCount> m_debugVertexBuffer;
    std::array<std::size_t, kFrameRingCount> m_debugVertexCapacity{};
    std::array<nvrhi::BufferHandle, kFrameRingCount> m_particleVertexBuffer;
    std::array<std::size_t, kFrameRingCount> m_particleVertexCapacity{};
    std::array<nvrhi::BufferHandle, kFrameRingCount> m_uiVertexBuffer;
    std::array<std::size_t, kFrameRingCount> m_uiVertexCapacity{};

    // Clustered Forward+ (16x9x24 分簇光照)、Indirect Draw 与 TAA 时域抗锯齿资源
    nvrhi::BufferHandle m_clusterCullUbo;
    std::array<nvrhi::BufferHandle, kFrameRingCount> m_clusterLightBuffer;
    nvrhi::BufferHandle m_clusterGridBuffer;
    nvrhi::BufferHandle m_clusterIndexBuffer;
    nvrhi::BindingLayoutHandle m_clusterCullLayout;
    nvrhi::ComputePipelineHandle m_clusterCullPipeline;
    std::array<nvrhi::BindingSetHandle, kFrameRingCount> m_clusterCullBs;

    std::array<nvrhi::BufferHandle, kFrameRingCount> m_indirectArgsBuffer;
    std::array<std::size_t, kFrameRingCount> m_indirectArgsCapacity{};

    nvrhi::BufferHandle m_taaUbo;
    nvrhi::BindingLayoutHandle m_taaLayout;
    nvrhi::GraphicsPipelineHandle m_taaPipeline;
    std::array<nvrhi::TextureHandle, 2> m_taaHistoryTex;
    std::array<nvrhi::FramebufferHandle, 2> m_taaHistoryFb;
    std::array<nvrhi::BindingSetHandle, 2> m_taaBs;
    int m_taaReadIdx = 0;
    bool m_taaHistoryValid = false;
    const World* m_taaWorldPtr = nullptr;
    Mat4 m_taaPrevViewProj{1.0f};
    Vec3 m_taaPrevCamPos{0.0f};
    Vec3 m_taaPrevCamFwd{0.0f, 0.0f, -1.0f};

    float m_elapsedTime = 0.0f;
    bool m_lastFrameUsedDirectBackBuffer = false;
    bool m_initialized = false;
};

} // namespace vipterra
