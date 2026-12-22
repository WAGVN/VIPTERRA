/**
 * @file SceneRenderer.cpp
 * @brief VIPTERRA 生产级前向 PBR 渲染管线实现（Shadow + DepthNormal + SSAO + HDR PBR + Skybox + DebugDraw + ToneMap）
 */

#include "vipterra/renderer/SceneRenderer.h"
#include "vipterra/asset/ProceduralMesh.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"
#include "vipterra/ecs/TransformSystem.h"
#include "vipterra/rhi/ShaderCompiler.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <random>

namespace vipterra {

namespace {

struct ShadowUboData {
    Mat4 lightViewProj;
    Mat4 model;
};

struct DepthNormalUboData {
    Mat4 model;
    Mat4 view;
    Mat4 proj;
    Mat4 normalView;
};

struct SsaoUboData {
    Mat4 proj;
    Mat4 invProj;
    Vec4 samples[32];
    Vec4 params;
    Vec4 noiseScale;
};

struct BlurUboData {
    Vec4 texelSize;
};

struct LightGpuData {
    Vec4 positionType;
    Vec4 directionRange;
    Vec4 colorIntensity;
    Vec4 spotParams;
};

struct SceneUboData {
    Mat4 viewProj;
    Mat4 view;
    Mat4 proj;
    Mat4 cascadeViewProj[4];
    Vec4 cascadeSplits;
    Vec4 cameraPos;
    Vec4 renderFlags;
    Vec4 shadowParams;
    Vec4 screenParams;
    Vec4 fogParams1;
    Vec4 fogParams2;
    Vec4 timeParams;
    LightGpuData lights[16];
};

struct ObjectUboData {
    Mat4 model;
    Mat4 normalMat;
    Vec4 baseColorFactor;
    Vec4 materialParams;
    Vec4 emissiveAlpha;
    Vec4 texFlags;
    Vec4 extraFlags;
    Vec4 uvTransform;
    Vec4 styleParams;
    Vec4 toonShadowParams;
    Vec4 rimParams;
    Vec4 waterRimExtra;
    Vec4 outlineColor;
};

struct InstanceGpuData {
    Vec4 col0;
    Vec4 col1;
    Vec4 col2;
    Vec4 col3;
    Vec4 color;
};

struct BoneUboData {
    Mat4 bones[kMaxBones];
};

const BoneUboData& IdentityBoneUbo() {
    static const BoneUboData kIdentity = []() {
        BoneUboData d{};
        for (auto& m : d.bones) m = Mat4(1.0f);
        return d;
    }();
    return kIdentity;
}

const AnimatorComponent* FindEntityAnimator(const World& world, Entity e) {
    if (const auto* a = world.GetComponent<AnimatorComponent>(e)) return a;
    const Entity p = world.GetParent(e);
    if (world.IsAlive(p)) return world.GetComponent<AnimatorComponent>(p);
    return nullptr;
}

// Gribb-Hartmann 6 平面视锥体提取与世界包围盒相交裁剪
struct Frustum6 {
    Vec4 planes[6];
};

Frustum6 ExtractFrustum(const Mat4& vp) {
    Frustum6 f{};
    const Vec4 r0(vp[0][0], vp[1][0], vp[2][0], vp[3][0]);
    const Vec4 r1(vp[0][1], vp[1][1], vp[2][1], vp[3][1]);
    const Vec4 r2(vp[0][2], vp[1][2], vp[2][2], vp[3][2]);
    const Vec4 r3(vp[0][3], vp[1][3], vp[2][3], vp[3][3]);
    f.planes[0] = r3 + r0; // Left
    f.planes[1] = r3 - r0; // Right
    f.planes[2] = r3 + r1; // Bottom
    f.planes[3] = r3 - r1; // Top
    f.planes[4] = r2;      // Near (Vulkan [0,1])
    f.planes[5] = r3 - r2; // Far
    for (auto& p : f.planes) {
        const float len = glm::length(Vec3(p));
        if (len > 1e-6f) p /= len;
    }
    return f;
}

bool IsAabbInFrustum(const Frustum6& f, const Mat4& worldMat, const AABB& localBounds) {
    if (!localBounds.valid) return true;
    const Vec3 cLocal = localBounds.Center();
    const Vec3 eLocal = localBounds.Extents();
    const Vec3 cWorld = Vec3(worldMat * Vec4(cLocal, 1.0f));
    const Vec3 ax0 = Vec3(worldMat[0]) * eLocal.x;
    const Vec3 ax1 = Vec3(worldMat[1]) * eLocal.y;
    const Vec3 ax2 = Vec3(worldMat[2]) * eLocal.z;
    const Vec3 eWorld = glm::abs(ax0) + glm::abs(ax1) + glm::abs(ax2);

    for (const auto& p : f.planes) {
        const float r = std::abs(p.x) * eWorld.x + std::abs(p.y) * eWorld.y + std::abs(p.z) * eWorld.z;
        const float d = glm::dot(Vec3(p), cWorld) + p.w;
        if (d + r < 0.0f) return false;
    }
    return true;
}

struct SkyboxUboData {
    Mat4 viewNoTranslation;
    Mat4 proj;
    Vec4 params;
    Vec4 sunDir;
    Vec4 zenithColor;
    Vec4 horizonColor;
    Vec4 groundColor;
    Vec4 sunColor;
};

struct BloomUboData {
    Vec4 texelMode;
};

struct TonemapUboData {
    Vec4 params;
    Vec4 screenTint;
    Vec4 colorGrade;
};

struct ParticleUboData {
    Mat4 viewProj;
    Vec4 params;
};

struct UiCanvasUboData {
    Vec4 screenSize;
};

struct DebugUboData {
    Mat4 viewProj;
};

struct TerrainObjUboData {
    Mat4 model;
    Mat4 normalMat;
    Vec4 layerUvScales;
    Vec4 layerRoughness;
    Vec4 flags;
};

struct TerrainDrawItem {
    Entity entity;
    const TerrainComponent* tc = nullptr;
    const TransformComponent* tf = nullptr;
};

struct DrawItem {
    Entity entity;
    const MeshRendererComponent* mr = nullptr;
    const TransformComponent* tf = nullptr;
    const AnimatorComponent* anim = nullptr;
    std::string effectiveMeshPath;
    float distSqToCamera = 0.0f;
};

} // namespace

SceneRenderer::~SceneRenderer() {
    Shutdown();
}

Mat4 SceneRenderer::BuildVulkanPerspective(float fovDegrees, float aspect, float nearPlane, float farPlane) {
    Mat4 proj = glm::perspectiveRH_ZO(glm::radians(fovDegrees), std::max(aspect, 0.01f), nearPlane, farPlane);
    // Vulkan 裁剪空间 Y 轴向下，翻转投影 Y 分量即可保持右手系 +Y 朝上且三角形正面 CCW 绕序不变
    proj[1][1] *= -1.0f;
    return proj;
}

Mat4 SceneRenderer::BuildVulkanOrtho(float left, float right, float bottom, float top, float nearPlane, float farPlane) {
    Mat4 proj = glm::orthoRH_ZO(left, right, bottom, top, nearPlane, farPlane);
    proj[1][1] *= -1.0f;
    return proj;
}

bool SceneRenderer::Initialize(VulkanContext* context, AssetManager* assets, std::uint32_t width, std::uint32_t height) {
    if (m_initialized) return true;
    if (!context || !context->GetDevice() || !assets) return false;

    m_context = context;
    m_device = context->GetDevice();
    m_assets = assets;
    m_width = std::max(1u, width);
    m_height = std::max(1u, height);
    m_shadowResolution = m_settings.shadowMapResolution;

    if (!CreateSamplersAndDefaults()) return false;
    if (!CreateSsaoKernelAndNoise()) return false;
    if (!CreatePipelines()) return false;
    if (!CreateShadowTarget(m_shadowResolution)) return false;
    if (!CreateRenderTargets(m_width, m_height)) return false;

    if (!m_iblBaker.Initialize(m_device)) {
        VIPTERRA_LOG_ERROR("SceneRenderer", "IblBaker initialization failed");
        return false;
    }

    // 默认采用内置程序化保底天空，避免引擎硬编码外部游戏资产
    m_iblBaker.BakeFallback(m_ibl);

    // 预上传天空盒立方体
    MeshData skyCube = ProceduralMesh::CreateCube(2.0f);
    nvrhi::BufferDesc vbDesc;
    vbDesc.byteSize = skyCube.vertices.size() * sizeof(Vertex);
    vbDesc.isVertexBuffer = true;
    vbDesc.initialState = nvrhi::ResourceStates::VertexBuffer;
    vbDesc.keepInitialState = true;
    vbDesc.debugName = "SkyboxCubeVB";
    m_skyboxCube.vertexBuffer = m_device->createBuffer(vbDesc);

    nvrhi::BufferDesc ibDesc;
    ibDesc.byteSize = skyCube.indices.size() * sizeof(std::uint32_t);
    ibDesc.isIndexBuffer = true;
    ibDesc.initialState = nvrhi::ResourceStates::IndexBuffer;
    ibDesc.keepInitialState = true;
    ibDesc.debugName = "SkyboxCubeIB";
    m_skyboxCube.indexBuffer = m_device->createBuffer(ibDesc);
    m_skyboxCube.indexCount = static_cast<std::uint32_t>(skyCube.indices.size());

    auto cmd = m_device->createCommandList();
    cmd->open();
    cmd->writeBuffer(m_skyboxCube.vertexBuffer, skyCube.vertices.data(), vbDesc.byteSize);
    cmd->writeBuffer(m_skyboxCube.indexBuffer, skyCube.indices.data(), ibDesc.byteSize);
    cmd->close();
    m_device->executeCommandList(cmd);

    m_renderCmd = m_device->createCommandList();
    m_blitCmd = m_device->createCommandList();

    m_initialized = true;
    VIPTERRA_LOG_INFO("SceneRenderer", "PBR render pipeline initialized (", m_width, "x", m_height, ")");
    return true;
}

bool SceneRenderer::CreateSamplersAndDefaults() {
    m_linearClampSampler = m_device->createSampler(
        nvrhi::SamplerDesc().setAllFilters(true).setAllAddressModes(nvrhi::SamplerAddressMode::ClampToEdge)
    );
    m_linearRepeatSampler = m_device->createSampler(
        nvrhi::SamplerDesc().setAllFilters(true).setAllAddressModes(nvrhi::SamplerAddressMode::Repeat).setMaxAnisotropy(8.0f)
    );
    m_nearestRepeatSampler = m_device->createSampler(
        nvrhi::SamplerDesc().setAllFilters(false).setAllAddressModes(nvrhi::SamplerAddressMode::Repeat)
    );
    m_shadowSampler = m_device->createSampler(
        nvrhi::SamplerDesc()
            .setAllFilters(false)
            .setAllAddressModes(nvrhi::SamplerAddressMode::ClampToBorder)
            .setBorderColor(nvrhi::Color(1.0f, 1.0f, 1.0f, 1.0f))
    );

    auto make1x1 = [&](std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a, const char* name) {
        nvrhi::TextureDesc td;
        td.width = 1; td.height = 1;
        td.format = nvrhi::Format::RGBA8_UNORM;
        td.isShaderResource = true;
        td.initialState = nvrhi::ResourceStates::ShaderResource;
        td.keepInitialState = true;
        td.debugName = name;
        auto tex = m_device->createTexture(td);
        const std::uint8_t px[4] = {r, g, b, a};
        auto cmd = m_device->createCommandList();
        cmd->open();
        cmd->writeTexture(tex, 0, 0, px, 4);
        cmd->close();
        m_device->executeCommandList(cmd);
        return tex;
    };

    m_whiteTex = make1x1(255, 255, 255, 255, "DefaultWhite1x1");
    m_flatNormalTex = make1x1(128, 128, 255, 255, "DefaultNormal1x1");
    m_blackTex = make1x1(0, 0, 0, 255, "DefaultBlack1x1");

    auto makeVolatileUbo = [&](std::size_t bytes, const char* name, std::uint32_t maxVer = 256) {
        nvrhi::BufferDesc d;
        d.byteSize = bytes;
        d.isConstantBuffer = true;
        d.isVolatile = true;
        d.maxVersions = maxVer;
        d.debugName = name;
        return m_device->createBuffer(d);
    };

    m_shadowUbo = makeVolatileUbo(sizeof(ShadowUboData), "ShadowUBO", 8192);
    m_depthNormalUbo = makeVolatileUbo(sizeof(DepthNormalUboData), "DepthNormalUBO", 4096);
    m_objectUbo = makeVolatileUbo(sizeof(ObjectUboData), "ObjectUBO", 4096);
    m_terrainUbo = makeVolatileUbo(sizeof(TerrainObjUboData), "TerrainObjUBO", 256);
    m_boneUbo = makeVolatileUbo(sizeof(BoneUboData), "BoneUBO", 256);
    m_sceneUbo = makeVolatileUbo(sizeof(SceneUboData), "SceneUBO");
    m_ssaoUbo = makeVolatileUbo(sizeof(SsaoUboData), "SsaoUBO");
    m_blurUbo = makeVolatileUbo(sizeof(BlurUboData), "BlurUBO");
    m_skyboxUbo = makeVolatileUbo(sizeof(SkyboxUboData), "SkyboxUBO");
    m_bloomUbo = makeVolatileUbo(sizeof(BloomUboData), "BloomUBO", 16);
    m_tonemapUbo = makeVolatileUbo(sizeof(TonemapUboData), "TonemapUBO");
    m_particleUbo = makeVolatileUbo(sizeof(ParticleUboData), "ParticleUBO", 256);
    m_uiUbo = makeVolatileUbo(sizeof(UiCanvasUboData), "UiCanvasUBO", 512);
    m_debugUbo = makeVolatileUbo(sizeof(DebugUboData), "DebugUBO");

    return m_linearClampSampler && m_linearRepeatSampler && m_whiteTex && m_sceneUbo;
}

bool SceneRenderer::CreateSsaoKernelAndNoise() {
    std::mt19937 rng(20261219u);
    std::uniform_real_distribution<float> dist01(0.0f, 1.0f);
    std::uniform_real_distribution<float> distM11(-1.0f, 1.0f);

    // 32 个半球采样向量，使用二次加速权重使样本更集中于片元附近
    for (int i = 0; i < 32; ++i) {
        Vec3 s(distM11(rng), distM11(rng), dist01(rng));
        s = glm::normalize(s) * dist01(rng);
        float scale = static_cast<float>(i) / 32.0f;
        scale = 0.1f + 0.9f * (scale * scale);
        m_ssaoKernel[i] = Vec4(s * scale, 0.0f);
    }

    // 4x4 切线空间随机旋转噪声纹理
    Vec4 noise[16];
    for (int i = 0; i < 16; ++i) {
        const Vec3 n = glm::normalize(Vec3(distM11(rng), distM11(rng), 0.0f));
        noise[i] = Vec4(n, 0.0f);
    }

    nvrhi::TextureDesc td;
    td.width = 4; td.height = 4;
    td.format = nvrhi::Format::RGBA32_FLOAT;
    td.isShaderResource = true;
    td.initialState = nvrhi::ResourceStates::ShaderResource;
    td.keepInitialState = true;
    td.debugName = "SSAO_Noise4x4";
    m_ssaoNoiseTex = m_device->createTexture(td);

    auto cmd = m_device->createCommandList();
    cmd->open();
    cmd->writeTexture(m_ssaoNoiseTex, 0, 0, noise, 4 * sizeof(Vec4));
    cmd->close();
    m_device->executeCommandList(cmd);
    return m_ssaoNoiseTex != nullptr;
}

bool SceneRenderer::CreatePipelines() {
    auto shadowVS = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/shadow_depth.vert", ShaderStage::Vertex);
    auto shadowPS = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/shadow_depth.frag", ShaderStage::Fragment);
    auto dnVS     = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/depth_normal.vert", ShaderStage::Vertex);
    auto dnPS     = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/depth_normal.frag", ShaderStage::Fragment);
    auto fsVS     = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/fullscreen.vert", ShaderStage::Vertex);
    auto ssaoPS   = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/ssao.frag", ShaderStage::Fragment);
    auto blurPS   = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/ssao_blur.frag", ShaderStage::Fragment);
    auto pbrVS    = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/pbr_forward.vert", ShaderStage::Vertex);
    auto pbrPS    = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/pbr_forward.frag", ShaderStage::Fragment);
    auto outVS    = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/outline.vert", ShaderStage::Vertex);
    auto outPS    = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/outline.frag", ShaderStage::Fragment);
    auto instVS   = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/instanced_pbr.vert", ShaderStage::Vertex);
    auto instShVS = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/instanced_shadow.vert", ShaderStage::Vertex);
    auto instDnVS = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/instanced_depth_normal.vert", ShaderStage::Vertex);
    auto terVS    = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/terrain_splat.vert", ShaderStage::Vertex);
    auto terPS    = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/terrain_splat.frag", ShaderStage::Fragment);
    auto skyVS    = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/skybox.vert", ShaderStage::Vertex);
    auto skyPS    = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/skybox.frag", ShaderStage::Fragment);
    auto bloomPS  = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/bloom.frag", ShaderStage::Fragment);
    auto tmPS     = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/tonemap.frag", ShaderStage::Fragment);
    auto blitPS   = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/blit.frag", ShaderStage::Fragment);
    auto partVS   = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/particle.vert", ShaderStage::Vertex);
    auto partPS   = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/particle.frag", ShaderStage::Fragment);
    auto uiVS     = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/ui_canvas.vert", ShaderStage::Vertex);
    auto uiPS     = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/ui_canvas.frag", ShaderStage::Fragment);
    auto dbgVS    = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/debug_line.vert", ShaderStage::Vertex);
    auto dbgPS    = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/debug_line.frag", ShaderStage::Fragment);

    if (!shadowVS || !shadowPS || !dnVS || !dnPS || !fsVS || !ssaoPS || !blurPS ||
        !pbrVS || !pbrPS || !outVS || !outPS || !instVS || !instShVS || !instDnVS ||
        !terVS || !terPS || !skyVS || !skyPS || !bloomPS ||
        !tmPS || !blitPS || !partVS || !partPS || !uiVS || !uiPS || !dbgVS || !dbgPS) {
        VIPTERRA_LOG_ERROR("SceneRenderer", "One or more core shaders failed to compile");
        return false;
    }

    m_fullscreenVS = fsVS;
    m_blitPS = blitPS;

    // 标准 PBR 顶点输入布局（含 4 骨骼蒙皮属性）
    nvrhi::VertexAttributeDesc meshAttrs[7]{};
    meshAttrs[0].setName("POSITION").setFormat(nvrhi::Format::RGB32_FLOAT).setOffset(offsetof(Vertex, position)).setElementStride(sizeof(Vertex));
    meshAttrs[1].setName("NORMAL").setFormat(nvrhi::Format::RGB32_FLOAT).setOffset(offsetof(Vertex, normal)).setElementStride(sizeof(Vertex));
    meshAttrs[2].setName("TEXCOORD").setFormat(nvrhi::Format::RG32_FLOAT).setOffset(offsetof(Vertex, texCoord)).setElementStride(sizeof(Vertex));
    meshAttrs[3].setName("TANGENT").setFormat(nvrhi::Format::RGBA32_FLOAT).setOffset(offsetof(Vertex, tangent)).setElementStride(sizeof(Vertex));
    meshAttrs[4].setName("JOINTS").setFormat(nvrhi::Format::RGBA32_UINT).setOffset(offsetof(Vertex, joints)).setElementStride(sizeof(Vertex));
    meshAttrs[5].setName("WEIGHTS").setFormat(nvrhi::Format::RGBA32_FLOAT).setOffset(offsetof(Vertex, weights)).setElementStride(sizeof(Vertex));
    meshAttrs[6].setName("COLOR").setFormat(nvrhi::Format::RGBA32_FLOAT).setOffset(offsetof(Vertex, color)).setElementStride(sizeof(Vertex));
    m_meshInputLayout = m_device->createInputLayout(meshAttrs, 7);

    // GPU 实例化顶点输入布局（Slot 0 逐顶点 + Slot 1 逐实例矩阵与颜色）
    nvrhi::VertexAttributeDesc instAttrs[12]{};
    for (int i = 0; i < 7; ++i) instAttrs[i] = meshAttrs[i];
    instAttrs[7].setName("INST_COL0").setFormat(nvrhi::Format::RGBA32_FLOAT).setOffset(offsetof(InstanceGpuData, col0)).setElementStride(sizeof(InstanceGpuData)).setBufferIndex(1).setIsInstanced(true);
    instAttrs[8].setName("INST_COL1").setFormat(nvrhi::Format::RGBA32_FLOAT).setOffset(offsetof(InstanceGpuData, col1)).setElementStride(sizeof(InstanceGpuData)).setBufferIndex(1).setIsInstanced(true);
    instAttrs[9].setName("INST_COL2").setFormat(nvrhi::Format::RGBA32_FLOAT).setOffset(offsetof(InstanceGpuData, col2)).setElementStride(sizeof(InstanceGpuData)).setBufferIndex(1).setIsInstanced(true);
    instAttrs[10].setName("INST_COL3").setFormat(nvrhi::Format::RGBA32_FLOAT).setOffset(offsetof(InstanceGpuData, col3)).setElementStride(sizeof(InstanceGpuData)).setBufferIndex(1).setIsInstanced(true);
    instAttrs[11].setName("INST_COLOR").setFormat(nvrhi::Format::RGBA32_FLOAT).setOffset(offsetof(InstanceGpuData, color)).setElementStride(sizeof(InstanceGpuData)).setBufferIndex(1).setIsInstanced(true);
    m_instancedInputLayout = m_device->createInputLayout(instAttrs, 12);

    nvrhi::VertexAttributeDesc posOnlyAttr;
    posOnlyAttr.setName("POSITION").setFormat(nvrhi::Format::RGB32_FLOAT).setOffset(offsetof(Vertex, position)).setElementStride(sizeof(Vertex));
    m_posOnlyInputLayout = m_device->createInputLayout(&posOnlyAttr, 1);

    nvrhi::VertexAttributeDesc dbgAttrs[2]{};
    dbgAttrs[0].setName("POSITION").setFormat(nvrhi::Format::RGB32_FLOAT).setOffset(offsetof(DebugVertex, position)).setElementStride(sizeof(DebugVertex));
    dbgAttrs[1].setName("COLOR").setFormat(nvrhi::Format::RGBA32_FLOAT).setOffset(offsetof(DebugVertex, color)).setElementStride(sizeof(DebugVertex));
    m_debugInputLayout = m_device->createInputLayout(dbgAttrs, 2);

    nvrhi::VertexAttributeDesc partAttrs[3]{};
    partAttrs[0].setName("POSITION").setFormat(nvrhi::Format::RGB32_FLOAT).setOffset(offsetof(ParticleVertex, position)).setElementStride(sizeof(ParticleVertex));
    partAttrs[1].setName("TEXCOORD").setFormat(nvrhi::Format::RG32_FLOAT).setOffset(offsetof(ParticleVertex, texCoord)).setElementStride(sizeof(ParticleVertex));
    partAttrs[2].setName("COLOR").setFormat(nvrhi::Format::RGBA32_FLOAT).setOffset(offsetof(ParticleVertex, color)).setElementStride(sizeof(ParticleVertex));
    m_particleInputLayout = m_device->createInputLayout(partAttrs, 3);

    nvrhi::VertexAttributeDesc uiAttrs[3]{};
    uiAttrs[0].setName("POSITION").setFormat(nvrhi::Format::RG32_FLOAT).setOffset(offsetof(UiVertex, posPx)).setElementStride(sizeof(UiVertex));
    uiAttrs[1].setName("TEXCOORD").setFormat(nvrhi::Format::RG32_FLOAT).setOffset(offsetof(UiVertex, uv)).setElementStride(sizeof(UiVertex));
    uiAttrs[2].setName("COLOR").setFormat(nvrhi::Format::RGBA32_FLOAT).setOffset(offsetof(UiVertex, color)).setElementStride(sizeof(UiVertex));
    m_uiInputLayout = m_device->createInputLayout(uiAttrs, 3);

    // 1. Shadow Pass
    m_shadowLayout = m_device->createBindingLayout(
        nvrhi::BindingLayoutDesc()
            .setVisibility(nvrhi::ShaderType::Vertex)
            .setRegisterSpaceAndDescriptorSet(0)
            .setBindingOffsets(ZeroVulkanBindingOffsets())
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(1))
    );
    {
        nvrhi::FramebufferInfo fbi;
        fbi.setDepthFormat(nvrhi::Format::D32);
        nvrhi::GraphicsPipelineDesc pso;
        pso.VS = shadowVS;
        pso.PS = shadowPS;
        pso.inputLayout = m_meshInputLayout;
        pso.bindingLayouts = { m_shadowLayout };
        pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::Front;
        // 投影矩阵已翻转 Y 轴（Vulkan NDC 向下），右手 CCW 模型在屏幕空间表现为 CW，因此设为 false
        // 阴影贴图剔除正面渲染背面，彻底消除大平面与物体表面的自阴影条纹（Peter-Panning/Acne）
        pso.renderState.rasterState.frontCounterClockwise = false;
        pso.renderState.rasterState.depthBias = 1200;
        pso.renderState.rasterState.slopeScaledDepthBias = 2.0f;
        pso.renderState.depthStencilState.depthTestEnable = true;
        pso.renderState.depthStencilState.depthWriteEnable = true;
        pso.renderState.depthStencilState.depthFunc = nvrhi::ComparisonFunc::LessOrEqual;
        m_shadowPipeline = m_device->createGraphicsPipeline(pso, fbi);

        pso.VS = instShVS;
        pso.inputLayout = m_instancedInputLayout;
        m_instancedShadowPipeline = m_device->createGraphicsPipeline(pso, fbi);
    }

    // 2. Depth-Normal Prepass
    m_depthNormalLayout = m_device->createBindingLayout(
        nvrhi::BindingLayoutDesc()
            .setVisibility(nvrhi::ShaderType::Vertex)
            .setRegisterSpaceAndDescriptorSet(0)
            .setBindingOffsets(ZeroVulkanBindingOffsets())
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(1))
    );
    {
        nvrhi::FramebufferInfo fbi;
        fbi.addColorFormat(nvrhi::Format::RGBA16_FLOAT);
        fbi.setDepthFormat(nvrhi::Format::D32);
        nvrhi::GraphicsPipelineDesc pso;
        pso.VS = dnVS;
        pso.PS = dnPS;
        pso.inputLayout = m_meshInputLayout;
        pso.bindingLayouts = { m_depthNormalLayout };
        pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::Back;
        pso.renderState.rasterState.frontCounterClockwise = false;
        pso.renderState.depthStencilState.depthTestEnable = true;
        pso.renderState.depthStencilState.depthWriteEnable = true;
        pso.renderState.depthStencilState.depthFunc = nvrhi::ComparisonFunc::LessOrEqual;
        m_depthNormalPipeline = m_device->createGraphicsPipeline(pso, fbi);

        pso.VS = instDnVS;
        pso.inputLayout = m_instancedInputLayout;
        m_instancedDepthNormalPipeline = m_device->createGraphicsPipeline(pso, fbi);
    }

    // 3. SSAO + Blur
    m_ssaoLayout = m_device->createBindingLayout(
        nvrhi::BindingLayoutDesc()
            .setVisibility(nvrhi::ShaderType::Pixel)
            .setRegisterSpaceAndDescriptorSet(0)
            .setBindingOffsets(ZeroVulkanBindingOffsets())
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::Sampler(1))
            .addItem(nvrhi::BindingLayoutItem::Sampler(2))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(3))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(4))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(5))
    );
    m_ssaoBlurLayout = m_device->createBindingLayout(
        nvrhi::BindingLayoutDesc()
            .setVisibility(nvrhi::ShaderType::Pixel)
            .setRegisterSpaceAndDescriptorSet(0)
            .setBindingOffsets(ZeroVulkanBindingOffsets())
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::Sampler(1))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(3))
    );
    {
        nvrhi::FramebufferInfo fbi;
        fbi.addColorFormat(nvrhi::Format::R16_FLOAT);
        nvrhi::GraphicsPipelineDesc pso;
        pso.VS = fsVS;
        pso.PS = ssaoPS;
        pso.bindingLayouts = { m_ssaoLayout };
        pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::None;
        pso.renderState.depthStencilState.depthTestEnable = false;
        pso.renderState.depthStencilState.depthWriteEnable = false;
        m_ssaoPipeline = m_device->createGraphicsPipeline(pso, fbi);

        pso.PS = blurPS;
        pso.bindingLayouts = { m_ssaoBlurLayout };
        m_ssaoBlurPipeline = m_device->createGraphicsPipeline(pso, fbi);
    }

    // 4. Forward PBR Pass（双描述符集：set=0 全局场景，set=1 材质/物体）
    m_pbrSceneLayout = m_device->createBindingLayout(
        nvrhi::BindingLayoutDesc()
            .setVisibility(nvrhi::ShaderType::All)
            .setRegisterSpaceAndDescriptorSet(0)
            .setBindingOffsets(ZeroVulkanBindingOffsets())
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::Sampler(1))
            .addItem(nvrhi::BindingLayoutItem::Sampler(2))
            .addItem(nvrhi::BindingLayoutItem::Sampler(3))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(4))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(5))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(6))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(7))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(8))
            .addItem(nvrhi::BindingLayoutItem::Sampler(9))
    );
    m_pbrObjectLayout = m_device->createBindingLayout(
        nvrhi::BindingLayoutDesc()
            .setVisibility(nvrhi::ShaderType::All)
            .setRegisterSpaceAndDescriptorSet(1)
            .setBindingOffsets(ZeroVulkanBindingOffsets())
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(1))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(3))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(4))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(5))
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(6))
    );
    m_terrainObjectLayout = m_device->createBindingLayout(
        nvrhi::BindingLayoutDesc()
            .setVisibility(nvrhi::ShaderType::All)
            .setRegisterSpaceAndDescriptorSet(1)
            .setBindingOffsets(ZeroVulkanBindingOffsets())
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(1))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(3))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(4))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(5))
    );
    {
        nvrhi::FramebufferInfo fbi;
        fbi.addColorFormat(nvrhi::Format::RGBA16_FLOAT);
        fbi.setDepthFormat(nvrhi::Format::D32);

        nvrhi::GraphicsPipelineDesc pso;
        pso.VS = pbrVS;
        pso.PS = pbrPS;
        pso.inputLayout = m_meshInputLayout;
        pso.bindingLayouts = { m_pbrSceneLayout, m_pbrObjectLayout };
        pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::Back;
        pso.renderState.rasterState.frontCounterClockwise = false;
        pso.renderState.depthStencilState.depthTestEnable = true;
        pso.renderState.depthStencilState.depthWriteEnable = true;
        pso.renderState.depthStencilState.depthFunc = nvrhi::ComparisonFunc::LessOrEqual;
        m_pbrOpaquePipeline = m_device->createGraphicsPipeline(pso, fbi);

        pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::None;
        m_pbrDoubleSidedPipeline = m_device->createGraphicsPipeline(pso, fbi);

        pso.renderState.depthStencilState.depthWriteEnable = false;
        pso.renderState.blendState.targets[0].setBlendEnable(true)
            .setSrcBlend(nvrhi::BlendFactor::SrcAlpha)
            .setDestBlend(nvrhi::BlendFactor::InvSrcAlpha)
            .setBlendOp(nvrhi::BlendOp::Add)
            .setSrcBlendAlpha(nvrhi::BlendFactor::One)
            .setDestBlendAlpha(nvrhi::BlendFactor::InvSrcAlpha);
        m_pbrBlendPipeline = m_device->createGraphicsPipeline(pso, fbi);

        // 二次元背面法线挤出描边管线（Front-Face Culling）
        {
            nvrhi::GraphicsPipelineDesc oPso;
            oPso.VS = outVS;
            oPso.PS = outPS;
            oPso.inputLayout = m_meshInputLayout;
            oPso.bindingLayouts = { m_pbrSceneLayout, m_pbrObjectLayout };
            oPso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::Front;
            oPso.renderState.rasterState.frontCounterClockwise = false;
            oPso.renderState.depthStencilState.depthTestEnable = true;
            oPso.renderState.depthStencilState.depthWriteEnable = true;
            oPso.renderState.depthStencilState.depthFunc = nvrhi::ComparisonFunc::LessOrEqual;
            m_outlinePipeline = m_device->createGraphicsPipeline(oPso, fbi);
        }

        // GPU 实例化前向管线（Opaque / DoubleSided / Blend）
        {
            nvrhi::GraphicsPipelineDesc iPso;
            iPso.VS = instVS;
            iPso.PS = pbrPS;
            iPso.inputLayout = m_instancedInputLayout;
            iPso.bindingLayouts = { m_pbrSceneLayout, m_pbrObjectLayout };
            iPso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::Back;
            iPso.renderState.rasterState.frontCounterClockwise = false;
            iPso.renderState.depthStencilState.depthTestEnable = true;
            iPso.renderState.depthStencilState.depthWriteEnable = true;
            iPso.renderState.depthStencilState.depthFunc = nvrhi::ComparisonFunc::LessOrEqual;
            m_instancedPbrOpaquePipeline = m_device->createGraphicsPipeline(iPso, fbi);

            iPso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::None;
            m_instancedPbrDoubleSidedPipeline = m_device->createGraphicsPipeline(iPso, fbi);

            iPso.renderState.depthStencilState.depthWriteEnable = false;
            iPso.renderState.blendState.targets[0].setBlendEnable(true)
                .setSrcBlend(nvrhi::BlendFactor::SrcAlpha)
                .setDestBlend(nvrhi::BlendFactor::InvSrcAlpha)
                .setBlendOp(nvrhi::BlendOp::Add)
                .setSrcBlendAlpha(nvrhi::BlendFactor::One)
                .setDestBlendAlpha(nvrhi::BlendFactor::InvSrcAlpha);
            m_instancedPbrBlendPipeline = m_device->createGraphicsPipeline(iPso, fbi);
        }

        nvrhi::GraphicsPipelineDesc tPso;
        tPso.VS = terVS;
        tPso.PS = terPS;
        tPso.inputLayout = m_meshInputLayout;
        tPso.bindingLayouts = { m_pbrSceneLayout, m_terrainObjectLayout };
        tPso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::Back;
        tPso.renderState.rasterState.frontCounterClockwise = false;
        tPso.renderState.depthStencilState.depthTestEnable = true;
        tPso.renderState.depthStencilState.depthWriteEnable = true;
        tPso.renderState.depthStencilState.depthFunc = nvrhi::ComparisonFunc::LessOrEqual;
        m_terrainPipeline = m_device->createGraphicsPipeline(tPso, fbi);
    }

    // 5. Skybox & DebugDraw
    m_skyboxLayout = m_device->createBindingLayout(
        nvrhi::BindingLayoutDesc()
            .setVisibility(nvrhi::ShaderType::All)
            .setRegisterSpaceAndDescriptorSet(0)
            .setBindingOffsets(ZeroVulkanBindingOffsets())
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::Sampler(1))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))
    );
    {
        nvrhi::FramebufferInfo fbi;
        fbi.addColorFormat(nvrhi::Format::RGBA16_FLOAT);
        fbi.setDepthFormat(nvrhi::Format::D32);
        nvrhi::GraphicsPipelineDesc pso;
        pso.VS = skyVS;
        pso.PS = skyPS;
        pso.inputLayout = m_posOnlyInputLayout;
        pso.bindingLayouts = { m_skyboxLayout };
        pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::None;
        pso.renderState.depthStencilState.depthTestEnable = true;
        pso.renderState.depthStencilState.depthWriteEnable = false;
        pso.renderState.depthStencilState.depthFunc = nvrhi::ComparisonFunc::LessOrEqual;
        m_skyboxPipeline = m_device->createGraphicsPipeline(pso, fbi);
    }

    m_debugLayout = m_device->createBindingLayout(
        nvrhi::BindingLayoutDesc()
            .setVisibility(nvrhi::ShaderType::Vertex)
            .setRegisterSpaceAndDescriptorSet(0)
            .setBindingOffsets(ZeroVulkanBindingOffsets())
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
    );
    {
        nvrhi::FramebufferInfo fbi;
        fbi.addColorFormat(nvrhi::Format::RGBA16_FLOAT);
        fbi.setDepthFormat(nvrhi::Format::D32);
        nvrhi::GraphicsPipelineDesc pso;
        pso.VS = dbgVS;
        pso.PS = dbgPS;
        pso.inputLayout = m_debugInputLayout;
        pso.bindingLayouts = { m_debugLayout };
        pso.primType = nvrhi::PrimitiveType::LineList;
        pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::None;
        pso.renderState.depthStencilState.depthTestEnable = true;
        pso.renderState.depthStencilState.depthWriteEnable = false;
        pso.renderState.depthStencilState.depthFunc = nvrhi::ComparisonFunc::LessOrEqual;
        m_debugDepthPipeline = m_device->createGraphicsPipeline(pso, fbi);

        pso.renderState.depthStencilState.depthTestEnable = false;
        m_debugOverlayPipeline = m_device->createGraphicsPipeline(pso, fbi);
    }

    // 5C. 公告牌粒子渲染（Alpha 混合与加法混合）
    m_particleLayout = m_device->createBindingLayout(
        nvrhi::BindingLayoutDesc()
            .setVisibility(nvrhi::ShaderType::All)
            .setRegisterSpaceAndDescriptorSet(0)
            .setBindingOffsets(ZeroVulkanBindingOffsets())
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::Sampler(1))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))
    );
    {
        nvrhi::FramebufferInfo fbi;
        fbi.addColorFormat(nvrhi::Format::RGBA16_FLOAT);
        fbi.setDepthFormat(nvrhi::Format::D32);
        nvrhi::GraphicsPipelineDesc pso;
        pso.VS = partVS;
        pso.PS = partPS;
        pso.inputLayout = m_particleInputLayout;
        pso.bindingLayouts = { m_particleLayout };
        pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::None;
        pso.renderState.depthStencilState.depthTestEnable = true;
        pso.renderState.depthStencilState.depthWriteEnable = false;
        pso.renderState.depthStencilState.depthFunc = nvrhi::ComparisonFunc::LessOrEqual;
        pso.renderState.blendState.targets[0].setBlendEnable(true)
            .setSrcBlend(nvrhi::BlendFactor::SrcAlpha)
            .setDestBlend(nvrhi::BlendFactor::InvSrcAlpha)
            .setBlendOp(nvrhi::BlendOp::Add)
            .setSrcBlendAlpha(nvrhi::BlendFactor::One)
            .setDestBlendAlpha(nvrhi::BlendFactor::InvSrcAlpha);
        m_particleAlphaPipeline = m_device->createGraphicsPipeline(pso, fbi);

        pso.renderState.blendState.targets[0].setSrcBlend(nvrhi::BlendFactor::SrcAlpha)
            .setDestBlend(nvrhi::BlendFactor::One);
        m_particleAddPipeline = m_device->createGraphicsPipeline(pso, fbi);
    }

    // 6. HDR Bloom + ToneMapping Pass + Blit Pass
    m_bloomLayout = m_device->createBindingLayout(
        nvrhi::BindingLayoutDesc()
            .setVisibility(nvrhi::ShaderType::Pixel)
            .setRegisterSpaceAndDescriptorSet(0)
            .setBindingOffsets(ZeroVulkanBindingOffsets())
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::Sampler(1))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))
    );
    {
        nvrhi::FramebufferInfo fbi;
        fbi.addColorFormat(nvrhi::Format::RGBA16_FLOAT);
        nvrhi::GraphicsPipelineDesc pso;
        pso.VS = fsVS;
        pso.PS = bloomPS;
        pso.bindingLayouts = { m_bloomLayout };
        pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::None;
        pso.renderState.depthStencilState.depthTestEnable = false;
        pso.renderState.depthStencilState.depthWriteEnable = false;
        m_bloomPipeline = m_device->createGraphicsPipeline(pso, fbi);
    }

    m_tonemapLayout = m_device->createBindingLayout(
        nvrhi::BindingLayoutDesc()
            .setVisibility(nvrhi::ShaderType::Pixel)
            .setRegisterSpaceAndDescriptorSet(0)
            .setBindingOffsets(ZeroVulkanBindingOffsets())
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::Sampler(1))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(3))
    );
    {
        nvrhi::FramebufferInfo fbi;
        fbi.addColorFormat(nvrhi::Format::RGBA8_UNORM);
        nvrhi::GraphicsPipelineDesc pso;
        pso.VS = fsVS;
        pso.PS = tmPS;
        pso.bindingLayouts = { m_tonemapLayout };
        pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::None;
        pso.renderState.depthStencilState.depthTestEnable = false;
        pso.renderState.depthStencilState.depthWriteEnable = false;
        m_tonemapPipeline = m_device->createGraphicsPipeline(pso, fbi);
    }

    m_blitLayout = m_device->createBindingLayout(
        nvrhi::BindingLayoutDesc()
            .setVisibility(nvrhi::ShaderType::Pixel)
            .setRegisterSpaceAndDescriptorSet(0)
            .setBindingOffsets(ZeroVulkanBindingOffsets())
            .addItem(nvrhi::BindingLayoutItem::Sampler(0))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(1))
    );

    // 7. 纯 NVRHI 运行期 2D UI/HUD 画布（直接渲染至 LDR 目标）
    m_uiLayout = m_device->createBindingLayout(
        nvrhi::BindingLayoutDesc()
            .setVisibility(nvrhi::ShaderType::All)
            .setRegisterSpaceAndDescriptorSet(0)
            .setBindingOffsets(ZeroVulkanBindingOffsets())
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::Sampler(1))
            .addItem(nvrhi::BindingLayoutItem::Sampler(2))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(3))
    );
    {
        nvrhi::FramebufferInfo fbi;
        fbi.addColorFormat(nvrhi::Format::RGBA8_UNORM);
        nvrhi::GraphicsPipelineDesc pso;
        pso.VS = uiVS;
        pso.PS = uiPS;
        pso.inputLayout = m_uiInputLayout;
        pso.bindingLayouts = { m_uiLayout };
        pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::None;
        pso.renderState.depthStencilState.depthTestEnable = false;
        pso.renderState.depthStencilState.depthWriteEnable = false;
        pso.renderState.blendState.targets[0].setBlendEnable(true)
            .setSrcBlend(nvrhi::BlendFactor::SrcAlpha)
            .setDestBlend(nvrhi::BlendFactor::InvSrcAlpha)
            .setBlendOp(nvrhi::BlendOp::Add)
            .setSrcBlendAlpha(nvrhi::BlendFactor::One)
            .setDestBlendAlpha(nvrhi::BlendFactor::InvSrcAlpha);
        m_uiPipeline = m_device->createGraphicsPipeline(pso, fbi);
    }

    // UBO 独占型 BindingSet 仅需创建一次（配合 VolatileConstantBuffer 动态偏移每帧零分配复用）
    m_shadowBs = m_device->createBindingSet(
        nvrhi::BindingSetDesc()
            .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_shadowUbo))
            .addItem(nvrhi::BindingSetItem::ConstantBuffer(1, m_boneUbo)),
        m_shadowLayout
    );
    m_depthNormalBs = m_device->createBindingSet(
        nvrhi::BindingSetDesc()
            .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_depthNormalUbo))
            .addItem(nvrhi::BindingSetItem::ConstantBuffer(1, m_boneUbo)),
        m_depthNormalLayout
    );
    m_debugBs = m_device->createBindingSet(
        nvrhi::BindingSetDesc().addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_debugUbo)),
        m_debugLayout
    );

    return m_shadowPipeline && m_instancedShadowPipeline &&
           m_depthNormalPipeline && m_instancedDepthNormalPipeline &&
           m_ssaoPipeline && m_ssaoBlurPipeline &&
           m_pbrOpaquePipeline && m_outlinePipeline &&
           m_instancedPbrOpaquePipeline && m_skyboxPipeline &&
           m_tonemapPipeline && m_debugOverlayPipeline &&
           m_shadowBs && m_depthNormalBs && m_debugBs;
}

void SceneRenderer::ClearBackBufferCache() {
    m_backBufferFbs.clear();
}

void SceneRenderer::InvalidateMesh(const std::string& key) {
    if (key.empty()) return;
    if (m_meshCache.find(key) != m_meshCache.end()) {
        if (m_device) m_device->waitForIdle();
        m_meshCache.erase(key);
    }
}

void SceneRenderer::InvalidateTexture(const std::string& key) {
    if (key.empty()) return;
    if (m_textureCache.find(key) != m_textureCache.end()) {
        if (m_device) m_device->waitForIdle();
        m_textureCache.erase(key);
        m_objectBsCache.clear();
        m_terrainBsCache.clear();
        m_particleBsCache.clear();
        m_uiBsCache.clear();
    }
}

void SceneRenderer::InvalidatePassBindingSets() {
    m_ssaoBs = nullptr;
    m_blurBs = nullptr;
    m_pbrSceneBs = nullptr;
    m_skyboxBs = nullptr;
    m_bloomExtractBs = nullptr;
    m_bloomBlurHBs = nullptr;
    m_bloomBlurVBs = nullptr;
    m_tonemapBs = nullptr;
    m_blitBs = nullptr;
    m_backBufferFbs.clear();
}

bool SceneRenderer::CreateShadowTarget(std::uint32_t resolution) {
    InvalidatePassBindingSets();
    m_shadowResolution = std::max(256u, resolution);
    nvrhi::TextureDesc td;
    td.width = m_shadowResolution;
    td.height = m_shadowResolution;
    td.format = nvrhi::Format::D32;
    td.isRenderTarget = true;
    td.isShaderResource = true;
    td.initialState = nvrhi::ResourceStates::DepthWrite;
    td.keepInitialState = true;
    td.debugName = "ShadowMapD32";
    m_shadowDepthTex = m_device->createTexture(td);
    m_shadowFb = m_device->createFramebuffer(nvrhi::FramebufferDesc().setDepthAttachment(m_shadowDepthTex));
    return m_shadowDepthTex && m_shadowFb;
}

bool SceneRenderer::CreateRenderTargets(std::uint32_t width, std::uint32_t height) {
    InvalidatePassBindingSets();
    m_width = std::max(1u, width);
    m_height = std::max(1u, height);

    auto makeRt = [&](nvrhi::Format fmt, const char* name, bool depth = false) {
        nvrhi::TextureDesc td;
        td.width = m_width;
        td.height = m_height;
        td.format = fmt;
        td.isRenderTarget = true;
        td.isShaderResource = true;
        td.initialState = depth ? nvrhi::ResourceStates::DepthWrite : nvrhi::ResourceStates::ShaderResource;
        td.keepInitialState = true;
        td.debugName = name;
        return m_device->createTexture(td);
    };

    m_viewNormalTex = makeRt(nvrhi::Format::RGBA16_FLOAT, "ViewNormalRT");
    m_mainDepthTex  = makeRt(nvrhi::Format::D32, "MainDepthRT", true);
    m_ssaoRawTex    = makeRt(nvrhi::Format::R16_FLOAT, "SsaoRawRT");
    m_ssaoBlurTex   = makeRt(nvrhi::Format::R16_FLOAT, "SsaoBlurRT");
    m_hdrColorTex   = makeRt(nvrhi::Format::RGBA16_FLOAT, "HdrColorRT");
    m_ldrColorTex   = makeRt(nvrhi::Format::RGBA8_UNORM, "LdrColorRT");

    m_bloomWidth = std::max(1u, m_width / 2u);
    m_bloomHeight = std::max(1u, m_height / 2u);
    auto makeBloomRt = [&](const char* name) {
        nvrhi::TextureDesc td;
        td.width = m_bloomWidth;
        td.height = m_bloomHeight;
        td.format = nvrhi::Format::RGBA16_FLOAT;
        td.isRenderTarget = true;
        td.isShaderResource = true;
        td.initialState = nvrhi::ResourceStates::ShaderResource;
        td.keepInitialState = true;
        td.debugName = name;
        return m_device->createTexture(td);
    };
    m_bloomTexA = makeBloomRt("BloomRT_A");
    m_bloomTexB = makeBloomRt("BloomRT_B");

    m_depthNormalFb = m_device->createFramebuffer(
        nvrhi::FramebufferDesc().addColorAttachment(m_viewNormalTex).setDepthAttachment(m_mainDepthTex)
    );
    m_ssaoRawFb  = m_device->createFramebuffer(nvrhi::FramebufferDesc().addColorAttachment(m_ssaoRawTex));
    m_ssaoBlurFb = m_device->createFramebuffer(nvrhi::FramebufferDesc().addColorAttachment(m_ssaoBlurTex));
    m_bloomFbA   = m_device->createFramebuffer(nvrhi::FramebufferDesc().addColorAttachment(m_bloomTexA));
    m_bloomFbB   = m_device->createFramebuffer(nvrhi::FramebufferDesc().addColorAttachment(m_bloomTexB));
    m_hdrFb      = m_device->createFramebuffer(
        nvrhi::FramebufferDesc().addColorAttachment(m_hdrColorTex).setDepthAttachment(m_mainDepthTex)
    );
    m_ldrFb      = m_device->createFramebuffer(nvrhi::FramebufferDesc().addColorAttachment(m_ldrColorTex));

    return m_hdrFb && m_ldrFb && m_depthNormalFb && m_ssaoRawFb && m_ssaoBlurFb && m_bloomFbA && m_bloomFbB;
}

bool SceneRenderer::Resize(std::uint32_t width, std::uint32_t height) {
    if (!m_initialized || width == 0 || height == 0) return false;
    if (width == m_width && height == m_height) return true;
    m_device->waitForIdle();
    return CreateRenderTargets(width, height);
}

bool SceneRenderer::LoadHdriEnvironment(const std::string& hdriPath) {
    if (!m_device || !m_assets || hdriPath.empty()) return false;
    const ImageDataRGBA32F* hdri = m_assets->GetHdri(hdriPath);
    if (!hdri) {
        VIPTERRA_LOG_WARN("SceneRenderer", "Failed to load HDRI, keeping current environment: ", hdriPath);
        return false;
    }
    const bool baked = m_iblBaker.BakeFromHdri(*hdri, FileSystem::NormalizePath(hdriPath), m_ibl);
    if (baked) {
        InvalidatePassBindingSets();
    }
    return baked;
}

const SceneRenderer::GpuMesh* SceneRenderer::GetOrUploadMesh(const std::string& key, PrimitiveMeshType primitive) {
    const std::string cacheKey = !key.empty() ? key : AssetManager::PrimitiveKey(primitive);
    if (cacheKey.empty()) return nullptr;
    if (auto it = m_meshCache.find(cacheKey); it != m_meshCache.end()) {
        return &it->second;
    }

    const MeshData* mesh = m_assets->GetMesh(key, primitive);
    if (!mesh || mesh->vertices.empty() || mesh->indices.empty()) return nullptr;

    GpuMesh gpu;
    nvrhi::BufferDesc vbDesc;
    vbDesc.byteSize = mesh->vertices.size() * sizeof(Vertex);
    vbDesc.isVertexBuffer = true;
    vbDesc.initialState = nvrhi::ResourceStates::VertexBuffer;
    vbDesc.keepInitialState = true;
    vbDesc.debugName = "VB_" + cacheKey;
    gpu.vertexBuffer = m_device->createBuffer(vbDesc);

    nvrhi::BufferDesc ibDesc;
    ibDesc.byteSize = mesh->indices.size() * sizeof(std::uint32_t);
    ibDesc.isIndexBuffer = true;
    ibDesc.initialState = nvrhi::ResourceStates::IndexBuffer;
    ibDesc.keepInitialState = true;
    ibDesc.debugName = "IB_" + cacheKey;
    gpu.indexBuffer = m_device->createBuffer(ibDesc);
    gpu.indexCount = static_cast<std::uint32_t>(mesh->indices.size());
    gpu.bounds = mesh->bounds;

    auto cmd = m_device->createCommandList();
    cmd->open();
    cmd->writeBuffer(gpu.vertexBuffer, mesh->vertices.data(), vbDesc.byteSize);
    cmd->writeBuffer(gpu.indexBuffer, mesh->indices.data(), ibDesc.byteSize);
    cmd->close();
    m_device->executeCommandList(cmd);

    auto [it, ok] = m_meshCache.emplace(cacheKey, std::move(gpu));
    return &it->second;
}

nvrhi::TextureHandle SceneRenderer::GetOrUploadTexture(const std::string& key, bool srgb, bool isNormalMap) {
    if (key.empty()) return isNormalMap ? m_flatNormalTex : m_whiteTex;
    if (auto it = m_textureCache.find(key); it != m_textureCache.end()) {
        return it->second;
    }

    const ImageDataRGBA8* img = m_assets->GetTexture(key, srgb);
    if (!img || !img->IsValid()) {
        return isNormalMap ? m_flatNormalTex : m_whiteTex;
    }

    nvrhi::TextureDesc td;
    td.width = static_cast<std::uint32_t>(img->width);
    td.height = static_cast<std::uint32_t>(img->height);
    td.format = nvrhi::Format::RGBA8_UNORM; // sRGB 转换在着色器内显式执行，避免双重伽马
    td.isShaderResource = true;
    td.initialState = nvrhi::ResourceStates::ShaderResource;
    td.keepInitialState = true;
    td.debugName = "Tex_" + key;
    nvrhi::TextureHandle tex = m_device->createTexture(td);

    auto cmd = m_device->createCommandList();
    cmd->open();
    cmd->writeTexture(tex, 0, 0, img->pixels.data(), static_cast<std::size_t>(img->width) * 4);
    cmd->close();
    m_device->executeCommandList(cmd);

    m_textureCache.emplace(key, tex);
    return tex;
}

void SceneRenderer::RenderScene(
    World& world,
    const CameraViewOverride* cameraOverride,
    DebugDraw* debugDraw,
    const ParticleSystem* particles,
    UiCanvas* uiCanvas
) {
    if (!m_initialized) return;

    if (!m_ibl.valid) {
        m_iblBaker.BakeFallback(m_ibl);
        InvalidatePassBindingSets();
    }

    TransformSystem::UpdateAll(world);
    m_stats = RenderStats{};
    m_stats.viewportWidth = m_width;
    m_stats.viewportHeight = m_height;

    // 检查场景环境组件是否请求切换 HDRI
    float envIntensity = m_settings.iblIntensity;
    float envRotationRad = 0.0f;
    bool drawSkybox = m_settings.drawSkybox;
    float skyboxExposure = 1.0f;
    for (Entity e : world.View<EnvironmentComponent>()) {
        const auto* env = world.GetComponent<EnvironmentComponent>(e);
        if (!env) continue;
        envIntensity = env->intensity * m_settings.iblIntensity;
        envRotationRad = glm::radians(env->rotationYawDeg);
        drawSkybox = m_settings.drawSkybox && env->drawSkybox;
        skyboxExposure = env->skyboxExposure;
        if (!env->hdriPath.empty() && FileSystem::NormalizePath(env->hdriPath) != m_ibl.sourceHdriPath) {
            LoadHdriEnvironment(env->hdriPath);
        }
        break;
    }

    // 1. 确定当前渲染相机视图与投影矩阵
    Vec3 camPos(0.0f, 3.0f, 8.0f);
    Mat4 view = glm::lookAtRH(camPos, Vec3(0.0f, 1.0f, 0.0f), Vec3(0.0f, 1.0f, 0.0f));
    const float aspect = static_cast<float>(m_width) / static_cast<float>(std::max(1u, m_height));
    Mat4 proj = BuildVulkanPerspective(60.0f, aspect, 0.1f, 500.0f);
    Vec4 clearColor(0.07f, 0.08f, 0.11f, 1.0f);

    if (cameraOverride && cameraOverride->enabled) {
        camPos = cameraOverride->position;
        view = cameraOverride->view;
        proj = cameraOverride->proj;
        clearColor = cameraOverride->clearColor;
    } else {
        const Entity camEnt = world.GetPrimaryCamera();
        if (world.IsAlive(camEnt)) {
            const auto* tf = world.GetComponent<TransformComponent>(camEnt);
            const auto* cam = world.GetComponent<CameraComponent>(camEnt);
            camPos = tf->GetWorldPosition();
            view = glm::inverse(tf->worldMatrix);
            clearColor = cam->clearColor;
            if (cam->projectionType == ProjectionType::Perspective) {
                proj = BuildVulkanPerspective(cam->fovDegrees, aspect, cam->nearPlane, cam->farPlane);
            } else {
                const float h = cam->orthoSize * 0.5f;
                const float w = h * aspect;
                proj = BuildVulkanOrtho(-w, w, -h, h, cam->nearPlane, cam->farPlane);
            }
        }
    }
    const Mat4 viewProj = proj * view;

    // 2. 收集全部光源与阴影主方向光
    LightGpuData gpuLights[16]{};
    int lightCount = 0;
    Vec3 shadowLightDir = glm::normalize(Vec3(-0.45f, -0.82f, -0.35f));
    bool hasShadowLight = false;
    float shadowBias = m_settings.shadowBias;

    for (Entity e : world.View<TransformComponent, LightComponent>()) {
        if (lightCount >= 16) break;
        const auto* tag = world.GetComponent<TagComponent>(e);
        if (tag && !tag->active) continue;
        const auto* tf = world.GetComponent<TransformComponent>(e);
        const auto* lt = world.GetComponent<LightComponent>(e);

        const Vec3 dir = glm::normalize(Mat3(tf->worldMatrix) * Vec3(0.0f, 0.0f, -1.0f));
        LightGpuData& dst = gpuLights[lightCount++];
        dst.positionType = Vec4(tf->GetWorldPosition(), static_cast<float>(static_cast<int>(lt->type)));
        dst.directionRange = Vec4(dir, lt->range);
        dst.colorIntensity = Vec4(lt->color, lt->intensity);
        dst.spotParams = Vec4(
            std::cos(glm::radians(lt->spotInnerAngleDeg)),
            std::cos(glm::radians(lt->spotOuterAngleDeg)),
            lt->castShadows ? 1.0f : 0.0f,
            0.0f
        );

        if (lt->type == LightType::Directional && !hasShadowLight) {
            shadowLightDir = dir;
            hasShadowLight = lt->castShadows;
            shadowBias = lt->shadowBias;
        }
    }
    m_stats.lightCount = static_cast<std::uint32_t>(lightCount);

    // 构建 4 级级联阴影矩阵（反投影主相机视锥切片 + Texel Snapping + 修复正午垂直光 NaN）
    Mat4 cascadeViewProj[4]{};
    {
        const Mat4 invVP = glm::inverse(viewProj);
        const Vec2 ndcCorners[4] = { {-1.0f, -1.0f}, {1.0f, -1.0f}, {1.0f, 1.0f}, {-1.0f, 1.0f} };
        Vec3 nearWorld[4]{}, farWorld[4]{};
        float zNearView = 0.1f, zFarView = 500.0f;
        for (int k = 0; k < 4; ++k) {
            Vec4 nw = invVP * Vec4(ndcCorners[k].x, ndcCorners[k].y, 0.0f, 1.0f);
            Vec4 fw = invVP * Vec4(ndcCorners[k].x, ndcCorners[k].y, 1.0f, 1.0f);
            if (std::abs(nw.w) > 1e-6f) nw /= nw.w;
            if (std::abs(fw.w) > 1e-6f) fw /= fw.w;
            nearWorld[k] = Vec3(nw);
            farWorld[k]  = Vec3(fw);
            if (k == 0) {
                zNearView = -(view * nw).z;
                zFarView  = -(view * fw).z;
            }
        }

        const float splits[5] = {
            std::max(0.05f, zNearView),
            std::max(1.0f, m_settings.csmSplitDistances.x),
            std::max(2.0f, m_settings.csmSplitDistances.y),
            std::max(4.0f, m_settings.csmSplitDistances.z),
            std::max(8.0f, m_settings.csmSplitDistances.w)
        };
        const float denom = std::max(zFarView - zNearView, 1e-3f);
        const Vec3 safeUp = (std::abs(glm::dot(shadowLightDir, Vec3(0.0f, 1.0f, 0.0f))) > 0.98f)
            ? Vec3(0.0f, 0.0f, 1.0f)
            : Vec3(0.0f, 1.0f, 0.0f);
        const float quadRes = static_cast<float>(std::max(128u, m_shadowResolution / 2u));

        for (int c = 0; c < 4; ++c) {
            const float t0 = std::clamp((splits[c] - zNearView) / denom, 0.0f, 1.0f);
            const float t1 = std::clamp((splits[c + 1] - zNearView) / denom, 0.0f, 1.0f);
            Vec3 corners[8]{};
            Vec3 center(0.0f);
            for (int k = 0; k < 4; ++k) {
                corners[k]     = glm::mix(nearWorld[k], farWorld[k], t0);
                corners[k + 4] = glm::mix(nearWorld[k], farWorld[k], t1);
                center += corners[k] + corners[k + 4];
            }
            center /= 8.0f;

            float radius = 1.0f;
            for (int k = 0; k < 8; ++k) {
                radius = std::max(radius, glm::length(corners[k] - center));
            }
            radius = std::ceil(radius * 16.0f) / 16.0f;

            const Mat4 lightView = glm::lookAtRH(center - shadowLightDir * (radius + 60.0f), center, safeUp);
            const Mat4 lightProj = BuildVulkanOrtho(-radius, radius, -radius, radius, 0.5f, radius * 2.0f + 120.0f);
            Mat4 lvProj = lightProj * lightView;
            Vec4 shadowOrigin = lvProj * Vec4(0.0f, 0.0f, 0.0f, 1.0f);
            shadowOrigin *= (quadRes * 0.5f);
            const Vec4 rounded = glm::round(shadowOrigin);
            const Vec4 offset = (rounded - shadowOrigin) * (2.0f / quadRes);
            lvProj[3][0] += offset.x;
            lvProj[3][1] += offset.y;
            cascadeViewProj[c] = lvProj;
        }
    }

    // 3. 收集、LOD 选择、视锥剔除与不透明/透明分类
    const Frustum6 viewFrustum = ExtractFrustum(viewProj);
    std::vector<DrawItem> shadowCasters;
    std::vector<DrawItem> opaqueItems;
    std::vector<DrawItem> blendItems;
    for (Entity e : world.View<TransformComponent, MeshRendererComponent>()) {
        if (world.HasComponent<TerrainComponent>(e)) continue;
        const auto* tag = world.GetComponent<TagComponent>(e);
        if (tag && !tag->active) continue;
        const auto* mr = world.GetComponent<MeshRendererComponent>(e);
        if (!mr->visible) continue;
        const auto* tf = world.GetComponent<TransformComponent>(e);
        const float d2 = glm::length2(tf->GetWorldPosition() - camPos);
        const float dist = std::sqrt(d2);

        std::string meshKey = mr->meshPath;
        if (const auto* lod = world.GetComponent<LodGroupComponent>(e)) {
            if (lod->cullDistance > 0.0f && dist > lod->cullDistance) continue;
            if (!lod->levels.empty()) {
                meshKey = lod->levels.back().meshPath;
                for (const auto& lv : lod->levels) {
                    if (dist <= lv.maxDistance) {
                        meshKey = lv.meshPath;
                        break;
                    }
                }
            }
        }

        const AnimatorComponent* anim = FindEntityAnimator(world, e);
        const GpuMesh* meshGpu = GetOrUploadMesh(meshKey, mr->primitive);
        DrawItem di{ e, mr, tf, anim, meshKey, d2 };
        if (mr->castShadows) {
            shadowCasters.push_back(di);
        }

        // 未挂载蒙皮的刚性物体执行 6 平面视锥裁剪，大幅减少不可见绘制调用
        if (meshGpu && (!anim || anim->boneMatrices.empty()) &&
            !IsAabbInFrustum(viewFrustum, tf->worldMatrix, meshGpu->bounds)) {
            continue;
        }

        if (mr->material.alphaMode == AlphaMode::Blend) {
            blendItems.push_back(std::move(di));
        } else {
            opaqueItems.push_back(std::move(di));
        }
    }
    std::sort(blendItems.begin(), blendItems.end(), [](const DrawItem& a, const DrawItem& b) {
        return a.distSqToCamera > b.distSqToCamera;
    });
    std::vector<TerrainDrawItem> terrainItems;
    for (Entity e : world.View<TransformComponent, TerrainComponent>()) {
        const auto* tag = world.GetComponent<TagComponent>(e);
        if (tag && !tag->active) continue;
        const auto* tc = world.GetComponent<TerrainComponent>(e);
        const auto* tf = world.GetComponent<TransformComponent>(e);
        if (tc->meshKey.empty()) continue;
        terrainItems.push_back({e, tc, tf});
    }

    // 3B. 收集 GPU 硬件实例化网格并上传/更新实例缓冲区
    struct InstancedDrawItem {
        Entity entity;
        const InstancedMeshComponent* im = nullptr;
        const TransformComponent* tf = nullptr;
        const GpuMesh* mesh = nullptr;
        const GpuInstanceBuffer* instBuf = nullptr;
    };
    std::vector<InstancedDrawItem> instancedOpaqueItems;
    std::vector<InstancedDrawItem> instancedBlendItems;
    std::vector<InstancedDrawItem> instancedShadowCasters;
    for (Entity e : world.View<TransformComponent, InstancedMeshComponent>()) {
        const auto* tag = world.GetComponent<TagComponent>(e);
        if (tag && !tag->active) continue;
        auto* im = world.GetComponent<InstancedMeshComponent>(e);
        if (!im->visible || im->transforms.empty()) continue;
        const auto* tf = world.GetComponent<TransformComponent>(e);
        const GpuMesh* meshGpu = GetOrUploadMesh(im->meshPath, im->primitive);
        if (!meshGpu) continue;

        auto& gpuInst = m_instanceBufferCache[e.Pack()];
        const std::uint32_t count = static_cast<std::uint32_t>(im->transforms.size());
        if (im->dirty || !gpuInst.buffer || gpuInst.instanceCount != count) {
            std::vector<InstanceGpuData> gpuData(count);
            for (std::uint32_t i = 0; i < count; ++i) {
                const Mat4& m = im->transforms[i];
                gpuData[i].col0 = m[0];
                gpuData[i].col1 = m[1];
                gpuData[i].col2 = m[2];
                gpuData[i].col3 = m[3];
                gpuData[i].color = (i < im->colors.size()) ? im->colors[i] : Vec4(1.0f);
            }
            if (count > gpuInst.capacity || !gpuInst.buffer) {
                gpuInst.capacity = std::max<std::size_t>(count, 64);
                nvrhi::BufferDesc bd;
                bd.byteSize = gpuInst.capacity * sizeof(InstanceGpuData);
                bd.isVertexBuffer = true;
                bd.initialState = nvrhi::ResourceStates::VertexBuffer;
                bd.keepInitialState = true;
                bd.debugName = "InstanceVB_" + std::to_string(e.Pack());
                gpuInst.buffer = m_device->createBuffer(bd);
            }
            auto upCmd = m_device->createCommandList();
            upCmd->open();
            upCmd->writeBuffer(gpuInst.buffer, gpuData.data(), count * sizeof(InstanceGpuData));
            upCmd->close();
            m_device->executeCommandList(upCmd);
            gpuInst.instanceCount = count;
            im->dirty = false;
        }

        GetOrUploadTexture(im->material.baseColorTexture, true);
        GetOrUploadTexture(im->material.normalTexture, false, true);
        GetOrUploadTexture(im->material.metallicRoughnessTexture, false);
        GetOrUploadTexture(im->material.occlusionTexture, false);
        GetOrUploadTexture(im->material.emissiveTexture, true);

        InstancedDrawItem item{ e, im, tf, meshGpu, &gpuInst };
        if (im->castShadows) instancedShadowCasters.push_back(item);
        if (im->material.alphaMode == AlphaMode::Blend) instancedBlendItems.push_back(item);
        else instancedOpaqueItems.push_back(item);
    }

    m_stats.visibleMeshCount = static_cast<std::uint32_t>(
        opaqueItems.size() + blendItems.size() + terrainItems.size() + instancedOpaqueItems.size() + instancedBlendItems.size()
    );

    // 提前确保所有引用网格与纹理均已上传 GPU（含 Morph Target 变更检测与内存回收）
    std::vector<std::string> activeMorphKeys;
    auto ensureMeshForItem = [&](const DrawItem& item) {
        if (item.anim && !item.anim->morphWeights.empty()) {
            const MeshData* base = m_assets->GetMesh(item.effectiveMeshPath, item.mr->primitive);
            if (base && !base->morphTargets.empty()) {
                const std::string mKey = "morph://" + std::to_string(item.entity.Pack());
                activeMorphKeys.push_back(mKey);
                auto& prevWeights = m_morphWeightsCache[item.entity.Pack()];
                auto& gpu = m_meshCache[mKey];
                const bool weightsChanged = (prevWeights != item.anim->morphWeights) || !gpu.vertexBuffer;
                if (weightsChanged) {
                    MeshData morphed = base->ApplyMorphWeights(item.anim->morphWeights);
                    const std::size_t reqBytes = morphed.vertices.size() * sizeof(Vertex);
                    if (!gpu.vertexBuffer || gpu.indexCount != morphed.indices.size()) {
                        nvrhi::BufferDesc vbDesc;
                        vbDesc.byteSize = reqBytes;
                        vbDesc.isVertexBuffer = true;
                        vbDesc.initialState = nvrhi::ResourceStates::VertexBuffer;
                        vbDesc.keepInitialState = true;
                        vbDesc.debugName = "VB_" + mKey;
                        gpu.vertexBuffer = m_device->createBuffer(vbDesc);

                        nvrhi::BufferDesc ibDesc;
                        ibDesc.byteSize = morphed.indices.size() * sizeof(std::uint32_t);
                        ibDesc.isIndexBuffer = true;
                        ibDesc.initialState = nvrhi::ResourceStates::IndexBuffer;
                        ibDesc.keepInitialState = true;
                        gpu.indexBuffer = m_device->createBuffer(ibDesc);
                        gpu.indexCount = static_cast<std::uint32_t>(morphed.indices.size());
                    }
                    gpu.bounds = morphed.bounds;
                    auto upCmd = m_device->createCommandList();
                    upCmd->open();
                    upCmd->writeBuffer(gpu.vertexBuffer, morphed.vertices.data(), reqBytes);
                    upCmd->writeBuffer(gpu.indexBuffer, morphed.indices.data(), morphed.indices.size() * sizeof(std::uint32_t));
                    upCmd->close();
                    m_device->executeCommandList(upCmd);
                    prevWeights = item.anim->morphWeights;
                }
                return;
            }
        }
        GetOrUploadMesh(item.effectiveMeshPath, item.mr->primitive);
    };
    auto resolveEffectiveGpu = [&](const DrawItem& item) -> const GpuMesh* {
        if (item.anim && !item.anim->morphWeights.empty()) {
            if (auto it = m_meshCache.find("morph://" + std::to_string(item.entity.Pack())); it != m_meshCache.end()) {
                return &it->second;
            }
        }
        return GetOrUploadMesh(item.effectiveMeshPath, item.mr->primitive);
    };
    for (const auto& item : shadowCasters) {
        ensureMeshForItem(item);
    }
    for (const auto& item : opaqueItems) {
        ensureMeshForItem(item);
        GetOrUploadTexture(item.mr->material.baseColorTexture, true);
        GetOrUploadTexture(item.mr->material.normalTexture, false, true);
        GetOrUploadTexture(item.mr->material.metallicRoughnessTexture, false);
        GetOrUploadTexture(item.mr->material.occlusionTexture, false);
        GetOrUploadTexture(item.mr->material.emissiveTexture, true);
    }
    for (const auto& item : blendItems) {
        ensureMeshForItem(item);
        GetOrUploadTexture(item.mr->material.baseColorTexture, true);
        GetOrUploadTexture(item.mr->material.normalTexture, false, true);
        GetOrUploadTexture(item.mr->material.metallicRoughnessTexture, false);
        GetOrUploadTexture(item.mr->material.occlusionTexture, false);
        GetOrUploadTexture(item.mr->material.emissiveTexture, true);
    }
    for (const auto& tItem : terrainItems) {
        GetOrUploadMesh(tItem.tc->meshKey, PrimitiveMeshType::None);
        GetOrUploadTexture(tItem.tc->splatmapPath, false);
        for (int li = 0; li < 4; ++li) {
            GetOrUploadTexture(tItem.tc->layerAlbedoPaths[static_cast<std::size_t>(li)], true);
        }
    }
    // 回收已销毁实体的 Morph 与实例化 GPU 缓存，避免长期运行内存泄漏
    for (auto it = m_meshCache.begin(); it != m_meshCache.end(); ) {
        if (it->first.rfind("morph://", 0) == 0 &&
            std::find(activeMorphKeys.begin(), activeMorphKeys.end(), it->first) == activeMorphKeys.end()) {
            it = m_meshCache.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = m_morphWeightsCache.begin(); it != m_morphWeightsCache.end(); ) {
        const Entity e = Entity::Unpack(it->first);
        if (!world.IsAlive(e)) it = m_morphWeightsCache.erase(it);
        else ++it;
    }
    for (auto it = m_instanceBufferCache.begin(); it != m_instanceBufferCache.end(); ) {
        const Entity e = Entity::Unpack(it->first);
        if (!world.IsAlive(e) || !world.HasComponent<InstancedMeshComponent>(e)) it = m_instanceBufferCache.erase(it);
        else ++it;
    }

    // 懒创建当前 RenderTargets/IBL 对应的持久化通道 BindingSet（稳态帧零分配）
    if (!m_ssaoBs) {
        m_ssaoBs = m_device->createBindingSet(
            nvrhi::BindingSetDesc()
                .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_ssaoUbo))
                .addItem(nvrhi::BindingSetItem::Sampler(1, m_linearClampSampler))
                .addItem(nvrhi::BindingSetItem::Sampler(2, m_linearRepeatSampler))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(3, m_viewNormalTex))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(4, m_mainDepthTex))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(5, m_ssaoNoiseTex)),
            m_ssaoLayout
        );
    }
    if (!m_blurBs) {
        m_blurBs = m_device->createBindingSet(
            nvrhi::BindingSetDesc()
                .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_blurUbo))
                .addItem(nvrhi::BindingSetItem::Sampler(1, m_linearClampSampler))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(2, m_ssaoRawTex))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(3, m_viewNormalTex)),
            m_ssaoBlurLayout
        );
    }
    if (!m_pbrSceneBs) {
        m_pbrSceneBs = m_device->createBindingSet(
            nvrhi::BindingSetDesc()
                .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_sceneUbo))
                .addItem(nvrhi::BindingSetItem::Sampler(1, m_linearClampSampler))
                .addItem(nvrhi::BindingSetItem::Sampler(2, m_linearRepeatSampler))
                .addItem(nvrhi::BindingSetItem::Sampler(3, m_shadowSampler))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(4, m_ibl.irradianceMap))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(5, m_ibl.prefilterMap))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(6, m_ibl.brdfLut))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(7, m_shadowDepthTex))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(8, m_ssaoBlurTex))
                .addItem(nvrhi::BindingSetItem::Sampler(9, m_nearestRepeatSampler)),
            m_pbrSceneLayout
        );
    }
    if (!m_skyboxBs && m_ibl.envCubemap) {
        m_skyboxBs = m_device->createBindingSet(
            nvrhi::BindingSetDesc()
                .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_skyboxUbo))
                .addItem(nvrhi::BindingSetItem::Sampler(1, m_linearClampSampler))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(2, m_ibl.envCubemap)),
            m_skyboxLayout
        );
    }
    if (!m_bloomExtractBs) {
        m_bloomExtractBs = m_device->createBindingSet(
            nvrhi::BindingSetDesc()
                .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_bloomUbo))
                .addItem(nvrhi::BindingSetItem::Sampler(1, m_linearClampSampler))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(2, m_hdrColorTex)),
            m_bloomLayout
        );
    }
    if (!m_bloomBlurHBs) {
        m_bloomBlurHBs = m_device->createBindingSet(
            nvrhi::BindingSetDesc()
                .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_bloomUbo))
                .addItem(nvrhi::BindingSetItem::Sampler(1, m_linearClampSampler))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(2, m_bloomTexA)),
            m_bloomLayout
        );
    }
    if (!m_bloomBlurVBs) {
        m_bloomBlurVBs = m_device->createBindingSet(
            nvrhi::BindingSetDesc()
                .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_bloomUbo))
                .addItem(nvrhi::BindingSetItem::Sampler(1, m_linearClampSampler))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(2, m_bloomTexB)),
            m_bloomLayout
        );
    }
    if (!m_tonemapBs) {
        m_tonemapBs = m_device->createBindingSet(
            nvrhi::BindingSetDesc()
                .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_tonemapUbo))
                .addItem(nvrhi::BindingSetItem::Sampler(1, m_linearClampSampler))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(2, m_hdrColorTex))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(3, m_bloomTexA)),
            m_tonemapLayout
        );
    }

    // 预生成并预传粒子与 2D UiCanvas 使用的纹理资源（避免在主命令录制过程中开新命令列表）
    std::vector<ParticleDrawBatch> particleBatches;
    if (particles) {
        const Vec3 camRight(view[0][0], view[1][0], view[2][0]);
        const Vec3 camUp(view[0][1], view[1][1], view[2][1]);
        particles->BuildRenderBatches(world, camRight, camUp, particleBatches, camPos);
        for (const auto& pb : particleBatches) {
            GetOrUploadTexture(pb.texturePath, true);
        }
    }
    if (uiCanvas && m_assets) {
        uiCanvas->EnsureBuiltinFontRegistered(*m_assets);
        for (const auto& ub : uiCanvas->GetBatches()) {
            if (!ub.textureKey.empty()) {
                GetOrUploadTexture(ub.textureKey, true);
            }
        }
    }

    // 复用主命令列表录制本帧完整渲染管线命令
    if (!m_renderCmd) m_renderCmd = m_device->createCommandList();
    nvrhi::CommandListHandle cmd = m_renderCmd;
    cmd->open();

    // 辅助 Lambda：按需上传当前网格所需的骨骼蒙皮矩阵（静态网格仅上传一次单位阵）
    bool boneIsIdentity = false;
    auto uploadBonesIfNeeded = [&](const AnimatorComponent* anim) {
        if (anim && !anim->boneMatrices.empty()) {
            BoneUboData bd = IdentityBoneUbo();
            const std::size_t n = std::min<std::size_t>(anim->boneMatrices.size(), kMaxBones);
            std::memcpy(bd.bones, anim->boneMatrices.data(), n * sizeof(Mat4));
            cmd->writeBuffer(m_boneUbo, &bd, sizeof(bd));
            boneIsIdentity = false;
        } else if (!boneIsIdentity) {
            cmd->writeBuffer(m_boneUbo, &IdentityBoneUbo(), sizeof(BoneUboData));
            boneIsIdentity = true;
        }
    };

    // -------------------------------------------------------------------------
    // Pass 1：4 级级联方向光软阴影图集（2×2 Atlas）
    // -------------------------------------------------------------------------
    uploadBonesIfNeeded(nullptr);
    cmd->clearDepthStencilTexture(m_shadowDepthTex, nvrhi::AllSubresources, true, 1.0f, false, 0);
    if (m_settings.enableShadows && hasShadowLight) {
        const int halfResI = static_cast<int>(m_shadowResolution / 2u);
        const float halfResF = static_cast<float>(halfResI);

        for (int c = 0; c < 4; ++c) {
            const int qx = (c % 2) * halfResI;
            const int qy = (c / 2) * halfResI;
            const Frustum6 cascadeFrustum = ExtractFrustum(cascadeViewProj[c]);
            nvrhi::ViewportState vpState;
            vpState.viewports.push_back(nvrhi::Viewport(static_cast<float>(qx), static_cast<float>(qx) + halfResF,
                                                        static_cast<float>(qy), static_cast<float>(qy) + halfResF, 0.0f, 1.0f));
            vpState.scissorRects.push_back(nvrhi::Rect(qx, qx + halfResI, qy, qy + halfResI));

            for (const auto& item : shadowCasters) {
                const GpuMesh* mesh = resolveEffectiveGpu(item);
                if (!mesh) continue;
                if ((!item.anim || item.anim->boneMatrices.empty()) &&
                    !IsAabbInFrustum(cascadeFrustum, item.tf->worldMatrix, mesh->bounds)) {
                    continue;
                }

                ShadowUboData su{ cascadeViewProj[c], item.tf->worldMatrix };
                cmd->writeBuffer(m_shadowUbo, &su, sizeof(su));
                uploadBonesIfNeeded(item.anim);

                nvrhi::GraphicsState state;
                state.pipeline = m_shadowPipeline;
                state.framebuffer = m_shadowFb;
                state.bindings = { m_shadowBs };
                state.vertexBuffers = { { mesh->vertexBuffer, 0, 0 } };
                state.indexBuffer = { mesh->indexBuffer, nvrhi::Format::R32_UINT, 0 };
                state.viewport = vpState;
                cmd->setGraphicsState(state);
                cmd->drawIndexed(nvrhi::DrawArguments().setVertexCount(mesh->indexCount));
            }
            for (const auto& tItem : terrainItems) {
                if (!tItem.tc->castShadows) continue;
                const GpuMesh* mesh = GetOrUploadMesh(tItem.tc->meshKey, PrimitiveMeshType::None);
                if (!mesh) continue;
                ShadowUboData su{ cascadeViewProj[c], tItem.tf->worldMatrix };
                cmd->writeBuffer(m_shadowUbo, &su, sizeof(su));
                uploadBonesIfNeeded(nullptr);

                nvrhi::GraphicsState state;
                state.pipeline = m_shadowPipeline;
                state.framebuffer = m_shadowFb;
                state.bindings = { m_shadowBs };
                state.vertexBuffers = { { mesh->vertexBuffer, 0, 0 } };
                state.indexBuffer = { mesh->indexBuffer, nvrhi::Format::R32_UINT, 0 };
                state.viewport = vpState;
                cmd->setGraphicsState(state);
                cmd->drawIndexed(nvrhi::DrawArguments().setVertexCount(mesh->indexCount));
            }
            for (const auto& iItem : instancedShadowCasters) {
                ShadowUboData su{ cascadeViewProj[c], iItem.tf->worldMatrix };
                cmd->writeBuffer(m_shadowUbo, &su, sizeof(su));

                nvrhi::GraphicsState state;
                state.pipeline = m_instancedShadowPipeline;
                state.framebuffer = m_shadowFb;
                state.bindings = { m_shadowBs };
                state.vertexBuffers = { { iItem.mesh->vertexBuffer, 0, 0 }, { iItem.instBuf->buffer, 1, 0 } };
                state.indexBuffer = { iItem.mesh->indexBuffer, nvrhi::Format::R32_UINT, 0 };
                state.viewport = vpState;
                cmd->setGraphicsState(state);
                cmd->drawIndexed(nvrhi::DrawArguments().setVertexCount(iItem.mesh->indexCount).setInstanceCount(iItem.instBuf->instanceCount));
            }
        }
    }

    // -------------------------------------------------------------------------
    // Pass 2：Depth-Normal Prepass（生成视图法线 + 深度供 SSAO 采样）
    // -------------------------------------------------------------------------
    cmd->clearTextureFloat(m_viewNormalTex, nvrhi::AllSubresources, nvrhi::Color(0.0f, 0.0f, 1.0f, 1.0f));
    cmd->clearDepthStencilTexture(m_mainDepthTex, nvrhi::AllSubresources, true, 1.0f, false, 0);
    for (const auto& item : opaqueItems) {
        const GpuMesh* mesh = resolveEffectiveGpu(item);
        if (!mesh) continue;

        const Mat4 mv = view * item.tf->worldMatrix;
        DepthNormalUboData dnu{ item.tf->worldMatrix, view, proj, glm::transpose(glm::inverse(mv)) };
        cmd->writeBuffer(m_depthNormalUbo, &dnu, sizeof(dnu));
        uploadBonesIfNeeded(item.anim);

        nvrhi::GraphicsState state;
        state.pipeline = m_depthNormalPipeline;
        state.framebuffer = m_depthNormalFb;
        state.bindings = { m_depthNormalBs };
        state.vertexBuffers = { { mesh->vertexBuffer, 0, 0 } };
        state.indexBuffer = { mesh->indexBuffer, nvrhi::Format::R32_UINT, 0 };
        state.viewport.addViewportAndScissorRect(nvrhi::Viewport(static_cast<float>(m_width), static_cast<float>(m_height)));
        cmd->setGraphicsState(state);

        nvrhi::DrawArguments args;
        args.vertexCount = mesh->indexCount;
        cmd->drawIndexed(args);
    }
    for (const auto& tItem : terrainItems) {
        const GpuMesh* mesh = GetOrUploadMesh(tItem.tc->meshKey, PrimitiveMeshType::None);
        if (!mesh) continue;
        const Mat4 mv = view * tItem.tf->worldMatrix;
        DepthNormalUboData dnu{ tItem.tf->worldMatrix, view, proj, glm::transpose(glm::inverse(mv)) };
        cmd->writeBuffer(m_depthNormalUbo, &dnu, sizeof(dnu));
        uploadBonesIfNeeded(nullptr);

        nvrhi::GraphicsState state;
        state.pipeline = m_depthNormalPipeline;
        state.framebuffer = m_depthNormalFb;
        state.bindings = { m_depthNormalBs };
        state.vertexBuffers = { { mesh->vertexBuffer, 0, 0 } };
        state.indexBuffer = { mesh->indexBuffer, nvrhi::Format::R32_UINT, 0 };
        state.viewport.addViewportAndScissorRect(nvrhi::Viewport(static_cast<float>(m_width), static_cast<float>(m_height)));
        cmd->setGraphicsState(state);
        cmd->drawIndexed(nvrhi::DrawArguments().setVertexCount(mesh->indexCount));
    }
    for (const auto& iItem : instancedOpaqueItems) {
        const Mat4 mv = view * iItem.tf->worldMatrix;
        DepthNormalUboData dnu{ iItem.tf->worldMatrix, view, proj, glm::transpose(glm::inverse(mv)) };
        cmd->writeBuffer(m_depthNormalUbo, &dnu, sizeof(dnu));

        nvrhi::GraphicsState state;
        state.pipeline = m_instancedDepthNormalPipeline;
        state.framebuffer = m_depthNormalFb;
        state.bindings = { m_depthNormalBs };
        state.vertexBuffers = { { iItem.mesh->vertexBuffer, 0, 0 }, { iItem.instBuf->buffer, 1, 0 } };
        state.indexBuffer = { iItem.mesh->indexBuffer, nvrhi::Format::R32_UINT, 0 };
        state.viewport.addViewportAndScissorRect(nvrhi::Viewport(static_cast<float>(m_width), static_cast<float>(m_height)));
        cmd->setGraphicsState(state);
        cmd->drawIndexed(nvrhi::DrawArguments().setVertexCount(iItem.mesh->indexCount).setInstanceCount(iItem.instBuf->instanceCount));
    }

    // -------------------------------------------------------------------------
    // Pass 3：SSAO + 边缘保持双边滤波
    // -------------------------------------------------------------------------
    if (m_settings.enableSSAO) {
        SsaoUboData sData{};
        sData.proj = proj;
        sData.invProj = glm::inverse(proj);
        std::memcpy(sData.samples, m_ssaoKernel, sizeof(m_ssaoKernel));
        sData.params = Vec4(m_settings.ssaoRadius, m_settings.ssaoBias, m_settings.ssaoPower, 32.0f);
        sData.noiseScale = Vec4(static_cast<float>(m_width) / 4.0f, static_cast<float>(m_height) / 4.0f,
                                static_cast<float>(m_width), static_cast<float>(m_height));
        cmd->writeBuffer(m_ssaoUbo, &sData, sizeof(sData));

        nvrhi::GraphicsState st;
        st.pipeline = m_ssaoPipeline;
        st.framebuffer = m_ssaoRawFb;
        st.bindings = { m_ssaoBs };
        st.viewport.addViewportAndScissorRect(nvrhi::Viewport(static_cast<float>(m_width), static_cast<float>(m_height)));
        cmd->setGraphicsState(st);
        cmd->draw(nvrhi::DrawArguments().setVertexCount(3));

        BlurUboData bData{ Vec4(1.0f / m_width, 1.0f / m_height, 0.0f, 0.0f) };
        cmd->writeBuffer(m_blurUbo, &bData, sizeof(bData));
        nvrhi::GraphicsState bst;
        bst.pipeline = m_ssaoBlurPipeline;
        bst.framebuffer = m_ssaoBlurFb;
        bst.bindings = { m_blurBs };
        bst.viewport.addViewportAndScissorRect(nvrhi::Viewport(static_cast<float>(m_width), static_cast<float>(m_height)));
        cmd->setGraphicsState(bst);
        cmd->draw(nvrhi::DrawArguments().setVertexCount(3));
    } else {
        cmd->clearTextureFloat(m_ssaoBlurTex, nvrhi::AllSubresources, nvrhi::Color(1.0f, 1.0f, 1.0f, 1.0f));
    }

    // -------------------------------------------------------------------------
    // Pass 4：Main HDR Forward PBR Pass
    // -------------------------------------------------------------------------
    cmd->clearTextureFloat(m_hdrColorTex, nvrhi::AllSubresources, nvrhi::Color(clearColor.r, clearColor.g, clearColor.b, clearColor.a));
    // 清除 Prepass 深度以消除正交投影下的浮点深度冲突条纹（Pass 3 已完成 SSAO 采样）
    cmd->clearDepthStencilTexture(m_mainDepthTex, nvrhi::AllSubresources, true, 1.0f, false, 0);

    SceneUboData sceneData{};
    sceneData.viewProj = viewProj;
    sceneData.view = view;
    sceneData.proj = proj;
    for (int c = 0; c < 4; ++c) sceneData.cascadeViewProj[c] = cascadeViewProj[c];
    sceneData.cascadeSplits = m_settings.csmSplitDistances;
    sceneData.cameraPos = Vec4(camPos, m_settings.enableIBL ? envIntensity : 0.0f);
    sceneData.renderFlags = Vec4(
        (m_settings.enableShadows && hasShadowLight) ? 1.0f : 0.0f,
        m_settings.enableSSAO ? 1.0f : 0.0f,
        static_cast<float>(lightCount),
        m_settings.ssaoStrength
    );
    sceneData.shadowParams = Vec4(shadowBias, 0.02f, 1.0f / static_cast<float>(m_shadowResolution), envRotationRad);
    sceneData.screenParams = Vec4(1.0f / m_width, 1.0f / m_height, static_cast<float>(m_width), static_cast<float>(m_height));
    sceneData.fogParams1 = Vec4(m_settings.fogColor, m_settings.enableFog ? 1.0f : 0.0f);
    sceneData.fogParams2 = Vec4(m_settings.fogDensity, m_settings.fogStart, m_settings.fogHeightFalloff, m_settings.csmBiasScale);
    sceneData.timeParams = Vec4(m_elapsedTime, m_settings.skyLightMultiplier, m_settings.windDirection.x, m_settings.windDirection.y);
    std::memcpy(sceneData.lights, gpuLights, sizeof(gpuLights));
    cmd->writeBuffer(m_sceneUbo, &sceneData, sizeof(sceneData));

    auto fillObjectUbo = [&](ObjectUboData& obj, const Mat4& worldMat, const PbrMaterialData& mat, bool receiveShadows) {
        obj.model = worldMat;
        obj.normalMat = glm::transpose(glm::inverse(worldMat));
        obj.baseColorFactor = mat.baseColorFactor;
        obj.materialParams = Vec4(mat.metallicFactor, mat.roughnessFactor, mat.normalScale, mat.occlusionStrength);
        obj.emissiveAlpha = Vec4(mat.emissiveFactor, mat.alphaCutoff);
        obj.texFlags = Vec4(
            mat.baseColorTexture.empty() ? 0.0f : 1.0f,
            mat.normalTexture.empty() ? 0.0f : 1.0f,
            mat.metallicRoughnessTexture.empty() ? 0.0f : 1.0f,
            mat.occlusionTexture.empty() ? 0.0f : 1.0f
        );
        obj.extraFlags = Vec4(
            mat.emissiveTexture.empty() ? 0.0f : 1.0f,
            static_cast<float>(static_cast<int>(mat.alphaMode)),
            receiveShadows ? 1.0f : 0.0f,
            mat.nearestFilter ? 1.0f : 0.0f
        );
        obj.uvTransform = Vec4(mat.uvScale, mat.uvOffset);
        obj.styleParams = Vec4(static_cast<float>(static_cast<int>(mat.shadingModel)),
                               mat.toonShadowThreshold, mat.toonShadowSmoothness, mat.windStrength);
        obj.toonShadowParams = Vec4(mat.toonShadowColor, mat.windFrequency);
        obj.rimParams = Vec4(mat.rimColor, mat.rimPower);
        obj.waterRimExtra = Vec4(mat.rimIntensity, mat.waterWaveScale, mat.waterWaveSpeed, mat.outlineWidth);
        obj.outlineColor = mat.outlineColor;
    };

    auto getObjectBs = [&](const PbrMaterialData& mat) -> nvrhi::BindingSetHandle {
        nvrhi::TextureHandle tBase = GetOrUploadTexture(mat.baseColorTexture, true);
        nvrhi::TextureHandle tNrm  = GetOrUploadTexture(mat.normalTexture, false, true);
        nvrhi::TextureHandle tMr   = GetOrUploadTexture(mat.metallicRoughnessTexture, false);
        nvrhi::TextureHandle tOcc  = GetOrUploadTexture(mat.occlusionTexture, false);
        nvrhi::TextureHandle tEmi  = GetOrUploadTexture(mat.emissiveTexture, true);

        const MaterialTexKey matKey{{ tBase.Get(), tNrm.Get(), tMr.Get(), tOcc.Get(), tEmi.Get() }};
        auto& objBs = m_objectBsCache[matKey];
        if (!objBs) {
            objBs = m_device->createBindingSet(
                nvrhi::BindingSetDesc()
                    .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_objectUbo))
                    .addItem(nvrhi::BindingSetItem::Texture_SRV(1, tBase))
                    .addItem(nvrhi::BindingSetItem::Texture_SRV(2, tNrm))
                    .addItem(nvrhi::BindingSetItem::Texture_SRV(3, tMr))
                    .addItem(nvrhi::BindingSetItem::Texture_SRV(4, tOcc))
                    .addItem(nvrhi::BindingSetItem::Texture_SRV(5, tEmi))
                    .addItem(nvrhi::BindingSetItem::ConstantBuffer(6, m_boneUbo)),
                m_pbrObjectLayout
            );
        }
        return objBs;
    };

    auto drawPbrList = [&](const std::vector<DrawItem>& list, bool isBlendPass) {
        for (const auto& item : list) {
            const GpuMesh* mesh = resolveEffectiveGpu(item);
            if (!mesh) continue;
            const auto& mat = item.mr->material;

            ObjectUboData obj{};
            fillObjectUbo(obj, item.tf->worldMatrix, mat, item.mr->receiveShadows);
            cmd->writeBuffer(m_objectUbo, &obj, sizeof(obj));
            uploadBonesIfNeeded(item.anim);
            nvrhi::BindingSetHandle objBs = getObjectBs(mat);

            nvrhi::GraphicsState state;
            if (isBlendPass) state.pipeline = m_pbrBlendPipeline;
            else state.pipeline = mat.doubleSided ? m_pbrDoubleSidedPipeline : m_pbrOpaquePipeline;

            state.framebuffer = m_hdrFb;
            state.bindings = { m_pbrSceneBs, objBs };
            state.vertexBuffers = { { mesh->vertexBuffer, 0, 0 } };
            state.indexBuffer = { mesh->indexBuffer, nvrhi::Format::R32_UINT, 0 };
            state.viewport.addViewportAndScissorRect(nvrhi::Viewport(static_cast<float>(m_width), static_cast<float>(m_height)));
            cmd->setGraphicsState(state);
            cmd->drawIndexed(nvrhi::DrawArguments().setVertexCount(mesh->indexCount));

            ++m_stats.drawCalls;
            m_stats.triangleCount += mesh->indexCount / 3;

            // 二次元卡通背面挤出描边 Pass
            if (!isBlendPass && mat.outlineWidth > 0.0001f && m_outlinePipeline) {
                state.pipeline = m_outlinePipeline;
                cmd->setGraphicsState(state);
                cmd->drawIndexed(nvrhi::DrawArguments().setVertexCount(mesh->indexCount));
                ++m_stats.drawCalls;
                m_stats.triangleCount += mesh->indexCount / 3;
            }
        }
    };

    auto drawInstancedList = [&](const std::vector<InstancedDrawItem>& list, bool isBlendPass) {
        for (const auto& iItem : list) {
            const auto& mat = iItem.im->material;
            ObjectUboData obj{};
            fillObjectUbo(obj, iItem.tf->worldMatrix, mat, iItem.im->receiveShadows);
            cmd->writeBuffer(m_objectUbo, &obj, sizeof(obj));
            nvrhi::BindingSetHandle objBs = getObjectBs(mat);

            nvrhi::GraphicsState state;
            if (isBlendPass) state.pipeline = m_instancedPbrBlendPipeline;
            else state.pipeline = mat.doubleSided ? m_instancedPbrDoubleSidedPipeline : m_instancedPbrOpaquePipeline;
            state.framebuffer = m_hdrFb;
            state.bindings = { m_pbrSceneBs, objBs };
            state.vertexBuffers = { { iItem.mesh->vertexBuffer, 0, 0 }, { iItem.instBuf->buffer, 1, 0 } };
            state.indexBuffer = { iItem.mesh->indexBuffer, nvrhi::Format::R32_UINT, 0 };
            state.viewport.addViewportAndScissorRect(nvrhi::Viewport(static_cast<float>(m_width), static_cast<float>(m_height)));
            cmd->setGraphicsState(state);
            cmd->drawIndexed(nvrhi::DrawArguments().setVertexCount(iItem.mesh->indexCount).setInstanceCount(iItem.instBuf->instanceCount));

            ++m_stats.drawCalls;
            m_stats.triangleCount += (iItem.mesh->indexCount / 3) * iItem.instBuf->instanceCount;
        }
    };

    drawPbrList(opaqueItems, false);
    drawInstancedList(instancedOpaqueItems, false);

    // 绘制 4 层 Splatmap 高度图地形
    for (const auto& tItem : terrainItems) {
        const GpuMesh* mesh = GetOrUploadMesh(tItem.tc->meshKey, PrimitiveMeshType::None);
        if (!mesh) continue;

        TerrainObjUboData td{};
        td.model = tItem.tf->worldMatrix;
        td.normalMat = glm::transpose(glm::inverse(tItem.tf->worldMatrix));
        td.layerUvScales = tItem.tc->layerUvScales;
        td.layerRoughness = tItem.tc->layerRoughness;
        td.flags = Vec4(
            tItem.tc->splatmapPath.empty() ? 0.0f : 1.0f,
            tItem.tc->receiveShadows ? 1.0f : 0.0f,
            0.0f,
            0.0f
        );
        cmd->writeBuffer(m_terrainUbo, &td, sizeof(td));

        nvrhi::TextureHandle tSplat = GetOrUploadTexture(tItem.tc->splatmapPath, false);
        nvrhi::TextureHandle tL0 = GetOrUploadTexture(tItem.tc->layerAlbedoPaths[0], true);
        nvrhi::TextureHandle tL1 = GetOrUploadTexture(tItem.tc->layerAlbedoPaths[1], true);
        nvrhi::TextureHandle tL2 = GetOrUploadTexture(tItem.tc->layerAlbedoPaths[2], true);
        nvrhi::TextureHandle tL3 = GetOrUploadTexture(tItem.tc->layerAlbedoPaths[3], true);

        const MaterialTexKey tk{{ tSplat.Get(), tL0.Get(), tL1.Get(), tL2.Get(), tL3.Get() }};
        auto& tbs = m_terrainBsCache[tk];
        if (!tbs) {
            tbs = m_device->createBindingSet(
                nvrhi::BindingSetDesc()
                    .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_terrainUbo))
                    .addItem(nvrhi::BindingSetItem::Texture_SRV(1, tSplat))
                    .addItem(nvrhi::BindingSetItem::Texture_SRV(2, tL0))
                    .addItem(nvrhi::BindingSetItem::Texture_SRV(3, tL1))
                    .addItem(nvrhi::BindingSetItem::Texture_SRV(4, tL2))
                    .addItem(nvrhi::BindingSetItem::Texture_SRV(5, tL3)),
                m_terrainObjectLayout
            );
        }

        nvrhi::GraphicsState st;
        st.pipeline = m_terrainPipeline;
        st.framebuffer = m_hdrFb;
        st.bindings = { m_pbrSceneBs, tbs };
        st.vertexBuffers = { { mesh->vertexBuffer, 0, 0 } };
        st.indexBuffer = { mesh->indexBuffer, nvrhi::Format::R32_UINT, 0 };
        st.viewport.addViewportAndScissorRect(nvrhi::Viewport(static_cast<float>(m_width), static_cast<float>(m_height)));
        cmd->setGraphicsState(st);
        cmd->drawIndexed(nvrhi::DrawArguments().setVertexCount(mesh->indexCount));

        ++m_stats.drawCalls;
        m_stats.triangleCount += mesh->indexCount / 3;
    }

    // -------------------------------------------------------------------------
    // Pass 5A：环境天空盒（HDRI 立方体贴图或程序化昼夜大气天空）
    // -------------------------------------------------------------------------
    if (drawSkybox && m_ibl.envCubemap && m_skyboxBs) {
        const Vec3 sunDirNorm = glm::length2(m_settings.sunDirection) > 1e-6f
            ? glm::normalize(m_settings.sunDirection)
            : Vec3(0.45f, 0.82f, 0.35f);
        SkyboxUboData sb{};
        sb.viewNoTranslation = Mat4(Mat3(view));
        sb.proj = proj;
        sb.params = Vec4(
            skyboxExposure,
            envRotationRad,
            static_cast<float>(static_cast<int>(m_settings.skyMode)),
            m_settings.skyTimeOfDay
        );
        sb.sunDir = Vec4(sunDirNorm, m_elapsedTime);
        sb.zenithColor = Vec4(m_settings.skyZenithColor, m_settings.cloudCoverage);
        sb.horizonColor = Vec4(m_settings.skyHorizonColor, m_settings.cloudSpeed);
        sb.groundColor = Vec4(m_settings.skyGroundColor, m_settings.starIntensity);
        sb.sunColor = Vec4(m_settings.sunColor, 1.0f);
        cmd->writeBuffer(m_skyboxUbo, &sb, sizeof(sb));

        nvrhi::GraphicsState st;
        st.pipeline = m_skyboxPipeline;
        st.framebuffer = m_hdrFb;
        st.bindings = { m_skyboxBs };
        st.vertexBuffers = { { m_skyboxCube.vertexBuffer, 0, 0 } };
        st.indexBuffer = { m_skyboxCube.indexBuffer, nvrhi::Format::R32_UINT, 0 };
        st.viewport.addViewportAndScissorRect(nvrhi::Viewport(static_cast<float>(m_width), static_cast<float>(m_height)));
        cmd->setGraphicsState(st);
        cmd->drawIndexed(nvrhi::DrawArguments().setVertexCount(m_skyboxCube.indexCount));
    }

    // 透明物体在天空盒之后绘制，确保正确混合背景色
    drawPbrList(blendItems, true);
    drawInstancedList(instancedBlendItems, true);

    // -------------------------------------------------------------------------
    // Pass 5B：DebugDraw（网格、碰撞体线框、3D 变换 Gizmo）
    // -------------------------------------------------------------------------
    DebugDraw localDbg;
    if (m_settings.drawGrid) localDbg.AddGrid(20.0f, 1.0f);
    if (m_settings.drawColliders) {
        for (Entity e : world.View<TransformComponent, ColliderComponent>()) {
            const auto* tf = world.GetComponent<TransformComponent>(e);
            const auto* col = world.GetComponent<ColliderComponent>(e);
            const Vec4 c = col->isTrigger ? Vec4(1.0f, 0.7f, 0.1f, 0.9f) : Vec4(0.15f, 0.95f, 0.35f, 0.9f);
            if (col->shapeType == ColliderShapeType::Box) {
                localDbg.AddBoxWireframe(glm::translate(tf->worldMatrix, col->centerOffset), col->boxHalfExtents, c, false);
            } else {
                localDbg.AddSphereWireframe(tf->GetWorldPosition() + col->centerOffset, col->sphereRadius, c, 24, false);
            }
        }
    }

    std::vector<DebugVertex> allDepth = localDbg.GetDepthLines();
    std::vector<DebugVertex> allOverlay = localDbg.GetOverlayLines();
    if (debugDraw) {
        allDepth.insert(allDepth.end(), debugDraw->GetDepthLines().begin(), debugDraw->GetDepthLines().end());
        allOverlay.insert(allOverlay.end(), debugDraw->GetOverlayLines().begin(), debugDraw->GetOverlayLines().end());
    }

    const std::size_t totalDbgVerts = allDepth.size() + allOverlay.size();
    if (totalDbgVerts > 0) {
        if (totalDbgVerts > m_debugVertexCapacity || !m_debugVertexBuffer) {
            m_debugVertexCapacity = std::max<std::size_t>(totalDbgVerts * 2, 4096);
            nvrhi::BufferDesc d;
            d.byteSize = m_debugVertexCapacity * sizeof(DebugVertex);
            d.isVertexBuffer = true;
            d.initialState = nvrhi::ResourceStates::VertexBuffer;
            d.keepInitialState = true;
            d.debugName = "DebugDrawVB";
            m_debugVertexBuffer = m_device->createBuffer(d);
        }

        std::vector<DebugVertex> combined;
        combined.reserve(totalDbgVerts);
        combined.insert(combined.end(), allDepth.begin(), allDepth.end());
        combined.insert(combined.end(), allOverlay.begin(), allOverlay.end());
        cmd->writeBuffer(m_debugVertexBuffer, combined.data(), combined.size() * sizeof(DebugVertex));

        DebugUboData dUbo{ viewProj };
        cmd->writeBuffer(m_debugUbo, &dUbo, sizeof(dUbo));

        if (!allDepth.empty()) {
            nvrhi::GraphicsState st;
            st.pipeline = m_debugDepthPipeline;
            st.framebuffer = m_hdrFb;
            st.bindings = { m_debugBs };
            st.vertexBuffers = { { m_debugVertexBuffer, 0, 0 } };
            st.viewport.addViewportAndScissorRect(nvrhi::Viewport(static_cast<float>(m_width), static_cast<float>(m_height)));
            cmd->setGraphicsState(st);
            cmd->draw(nvrhi::DrawArguments().setVertexCount(static_cast<std::uint32_t>(allDepth.size())));
        }
        if (!allOverlay.empty()) {
            nvrhi::GraphicsState st;
            st.pipeline = m_debugOverlayPipeline;
            st.framebuffer = m_hdrFb;
            st.bindings = { m_debugBs };
            st.vertexBuffers = { { m_debugVertexBuffer, 0, static_cast<std::uint64_t>(allDepth.size() * sizeof(DebugVertex)) } };
            st.viewport.addViewportAndScissorRect(nvrhi::Viewport(static_cast<float>(m_width), static_cast<float>(m_height)));
            cmd->setGraphicsState(st);
            cmd->draw(nvrhi::DrawArguments().setVertexCount(static_cast<std::uint32_t>(allOverlay.size())));
        }
    }

    // -------------------------------------------------------------------------
    // Pass 5C：公告牌粒子渲染（在 HDR 阶段绘制以获得真实 Bloom 辉光联动）
    // -------------------------------------------------------------------------
    if (!particleBatches.empty()) {
        std::vector<ParticleVertex> allPartVerts;
        for (const auto& pb : particleBatches) {
            allPartVerts.insert(allPartVerts.end(), pb.vertices.begin(), pb.vertices.end());
        }
        if (!allPartVerts.empty()) {
            if (allPartVerts.size() > m_particleVertexCapacity || !m_particleVertexBuffer) {
                m_particleVertexCapacity = std::max<std::size_t>(allPartVerts.size() * 2, 4096);
                nvrhi::BufferDesc d;
                d.byteSize = m_particleVertexCapacity * sizeof(ParticleVertex);
                d.isVertexBuffer = true;
                d.initialState = nvrhi::ResourceStates::VertexBuffer;
                d.keepInitialState = true;
                d.debugName = "ParticleVB";
                m_particleVertexBuffer = m_device->createBuffer(d);
            }
            cmd->writeBuffer(m_particleVertexBuffer, allPartVerts.data(), allPartVerts.size() * sizeof(ParticleVertex));

            std::size_t vOffset = 0;
            for (const auto& pb : particleBatches) {
                if (pb.vertices.empty()) continue;
                nvrhi::TextureHandle pTex = pb.texturePath.empty() ? m_whiteTex : GetOrUploadTexture(pb.texturePath, true);
                auto& pBs = m_particleBsCache[pTex.Get()];
                if (!pBs) {
                    pBs = m_device->createBindingSet(
                        nvrhi::BindingSetDesc()
                            .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_particleUbo))
                            .addItem(nvrhi::BindingSetItem::Sampler(1, m_linearClampSampler))
                            .addItem(nvrhi::BindingSetItem::Texture_SRV(2, pTex)),
                        m_particleLayout
                    );
                }
                ParticleUboData pu{ viewProj, Vec4(pb.texturePath.empty() ? 0.0f : 1.0f, 0.0f, 0.0f, 0.0f) };
                cmd->writeBuffer(m_particleUbo, &pu, sizeof(pu));

                nvrhi::GraphicsState st;
                st.pipeline = pb.additive ? m_particleAddPipeline : m_particleAlphaPipeline;
                st.framebuffer = m_hdrFb;
                st.bindings = { pBs };
                st.vertexBuffers = { { m_particleVertexBuffer, 0, static_cast<std::uint64_t>(vOffset * sizeof(ParticleVertex)) } };
                st.viewport.addViewportAndScissorRect(nvrhi::Viewport(static_cast<float>(m_width), static_cast<float>(m_height)));
                cmd->setGraphicsState(st);
                cmd->draw(nvrhi::DrawArguments().setVertexCount(static_cast<std::uint32_t>(pb.vertices.size())));

                vOffset += pb.vertices.size();
            }
        }
    }

    // -------------------------------------------------------------------------
    // Pass 6A：HDR Bloom 亮部提取与半分辨率双方向模糊
    // -------------------------------------------------------------------------
    if (m_settings.enableBloom && m_settings.bloomIntensity > 0.001f) {
        const float bw = static_cast<float>(m_bloomWidth);
        const float bh = static_cast<float>(m_bloomHeight);

        BloomUboData b0{ Vec4(1.0f / static_cast<float>(m_width), 1.0f / static_cast<float>(m_height), m_settings.bloomThreshold, 0.0f) };
        cmd->writeBuffer(m_bloomUbo, &b0, sizeof(b0));
        nvrhi::GraphicsState st0;
        st0.pipeline = m_bloomPipeline;
        st0.framebuffer = m_bloomFbA;
        st0.bindings = { m_bloomExtractBs };
        st0.viewport.addViewportAndScissorRect(nvrhi::Viewport(bw, bh));
        cmd->setGraphicsState(st0);
        cmd->draw(nvrhi::DrawArguments().setVertexCount(3));

        BloomUboData b1{ Vec4(1.0f / bw, 1.0f / bh, m_settings.bloomThreshold, 1.0f) };
        cmd->writeBuffer(m_bloomUbo, &b1, sizeof(b1));
        nvrhi::GraphicsState st1;
        st1.pipeline = m_bloomPipeline;
        st1.framebuffer = m_bloomFbB;
        st1.bindings = { m_bloomBlurHBs };
        st1.viewport.addViewportAndScissorRect(nvrhi::Viewport(bw, bh));
        cmd->setGraphicsState(st1);
        cmd->draw(nvrhi::DrawArguments().setVertexCount(3));

        BloomUboData b2{ Vec4(1.0f / bw, 1.0f / bh, m_settings.bloomThreshold, 2.0f) };
        cmd->writeBuffer(m_bloomUbo, &b2, sizeof(b2));
        nvrhi::GraphicsState st2;
        st2.pipeline = m_bloomPipeline;
        st2.framebuffer = m_bloomFbA;
        st2.bindings = { m_bloomBlurVBs };
        st2.viewport.addViewportAndScissorRect(nvrhi::Viewport(bw, bh));
        cmd->setGraphicsState(st2);
        cmd->draw(nvrhi::DrawArguments().setVertexCount(3));
    }

    // -------------------------------------------------------------------------
    // Pass 6B：HDR + Bloom -> LDR 色调映射与屏幕色调/渐晕后处理
    // -------------------------------------------------------------------------
    TonemapUboData tmData{
        Vec4(
            m_settings.exposure,
            static_cast<float>(static_cast<int>(m_settings.tonemapMode)),
            m_settings.gamma,
            m_settings.enableBloom ? m_settings.bloomIntensity : 0.0f
        ),
        Vec4(m_settings.screenTint, m_settings.vignetteIntensity),
        Vec4(m_settings.saturation, m_settings.contrast, 0.0f, 0.0f)
    };
    cmd->writeBuffer(m_tonemapUbo, &tmData, sizeof(tmData));

    nvrhi::GraphicsState tmSt;
    tmSt.pipeline = m_tonemapPipeline;
    tmSt.framebuffer = m_ldrFb;
    tmSt.bindings = { m_tonemapBs };
    tmSt.viewport.addViewportAndScissorRect(nvrhi::Viewport(static_cast<float>(m_width), static_cast<float>(m_height)));
    cmd->setGraphicsState(tmSt);
    cmd->draw(nvrhi::DrawArguments().setVertexCount(3));

    // -------------------------------------------------------------------------
    // Pass 7：纯 NVRHI 运行期 2D UI / HUD 画布叠加（零 ImGui 依赖）
    // -------------------------------------------------------------------------
    if (uiCanvas && !uiCanvas->GetBatches().empty()) {
        std::vector<UiVertex> allUiVerts;
        for (const auto& ub : uiCanvas->GetBatches()) {
            allUiVerts.insert(allUiVerts.end(), ub.vertices.begin(), ub.vertices.end());
        }
        if (!allUiVerts.empty()) {
            if (allUiVerts.size() > m_uiVertexCapacity || !m_uiVertexBuffer) {
                m_uiVertexCapacity = std::max<std::size_t>(allUiVerts.size() * 2, 8192);
                nvrhi::BufferDesc d;
                d.byteSize = m_uiVertexCapacity * sizeof(UiVertex);
                d.isVertexBuffer = true;
                d.initialState = nvrhi::ResourceStates::VertexBuffer;
                d.keepInitialState = true;
                d.debugName = "UiCanvasVB";
                m_uiVertexBuffer = m_device->createBuffer(d);
            }
            cmd->writeBuffer(m_uiVertexBuffer, allUiVerts.data(), allUiVerts.size() * sizeof(UiVertex));

            const float sw = uiCanvas->GetScreenWidth();
            const float sh = uiCanvas->GetScreenHeight();
            const float sx = static_cast<float>(m_width) / std::max(1.0f, sw);
            const float sy = static_cast<float>(m_height) / std::max(1.0f, sh);

            std::size_t vOffset = 0;
            for (const auto& ub : uiCanvas->GetBatches()) {
                if (ub.vertices.empty()) continue;
                const int minX = std::max(0, static_cast<int>(std::floor(ub.clipRect.x * sx)));
                const int minY = std::max(0, static_cast<int>(std::floor(ub.clipRect.y * sy)));
                const int maxX = std::min(static_cast<int>(m_width), static_cast<int>(std::ceil((ub.clipRect.x + ub.clipRect.z) * sx)));
                const int maxY = std::min(static_cast<int>(m_height), static_cast<int>(std::ceil((ub.clipRect.y + ub.clipRect.w) * sy)));
                if (maxX <= minX || maxY <= minY) {
                    vOffset += ub.vertices.size();
                    continue;
                }

                nvrhi::TextureHandle uTex = ub.textureKey.empty() ? m_whiteTex : GetOrUploadTexture(ub.textureKey, true);
                auto& uBs = m_uiBsCache[uTex.Get()];
                if (!uBs) {
                    uBs = m_device->createBindingSet(
                        nvrhi::BindingSetDesc()
                            .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_uiUbo))
                            .addItem(nvrhi::BindingSetItem::Sampler(1, m_linearClampSampler))
                            .addItem(nvrhi::BindingSetItem::Sampler(2, m_nearestRepeatSampler))
                            .addItem(nvrhi::BindingSetItem::Texture_SRV(3, uTex)),
                        m_uiLayout
                    );
                }

                UiCanvasUboData uu{ Vec4(sw, sh, ub.textureKey.empty() ? 0.0f : 1.0f, ub.nearestFilter ? 1.0f : 0.0f) };
                cmd->writeBuffer(m_uiUbo, &uu, sizeof(uu));

                nvrhi::GraphicsState st;
                st.pipeline = m_uiPipeline;
                st.framebuffer = m_ldrFb;
                st.bindings = { uBs };
                st.vertexBuffers = { { m_uiVertexBuffer, 0, static_cast<std::uint64_t>(vOffset * sizeof(UiVertex)) } };
                st.viewport.viewports.push_back(nvrhi::Viewport(static_cast<float>(m_width), static_cast<float>(m_height)));
                st.viewport.scissorRects.push_back(nvrhi::Rect(minX, maxX, minY, maxY));
                cmd->setGraphicsState(st);
                cmd->draw(nvrhi::DrawArguments().setVertexCount(static_cast<std::uint32_t>(ub.vertices.size())));

                vOffset += ub.vertices.size();
            }
        }
    }

    cmd->close();
    m_device->executeCommandList(cmd);
}

void SceneRenderer::CopyToBackBuffer(nvrhi::ITexture* backBuffer) {
    if (!m_initialized || !backBuffer || !m_ldrColorTex) return;
    if (!m_blitCmd) m_blitCmd = m_device->createCommandList();
    nvrhi::CommandListHandle cmd = m_blitCmd;
    cmd->open();
    // 使用 NVRHI 原生纹理复制将 LDR 结果写入交换链（尺寸匹配时零额外着色器开销）
    const auto& srcDesc = m_ldrColorTex->getDesc();
    const auto& dstDesc = backBuffer->getDesc();
    if (srcDesc.width == dstDesc.width && srcDesc.height == dstDesc.height && srcDesc.format == dstDesc.format) {
        cmd->copyTexture(backBuffer, nvrhi::TextureSlice{}, m_ldrColorTex, nvrhi::TextureSlice{});
    } else {
        // 格式不同（如交换链为 BGRA8 vs 离屏 RGBA8）时复用缓存的 Framebuffer 与 BindingSet
        auto& fb = m_backBufferFbs[backBuffer];
        if (!fb) {
            fb = m_device->createFramebuffer(nvrhi::FramebufferDesc().addColorAttachment(backBuffer));
        }
        if (!m_blitPipeline || m_blitCachedFormat != dstDesc.format) {
            nvrhi::FramebufferInfo fbi = fb->getFramebufferInfo();
            nvrhi::GraphicsPipelineDesc pso;
            pso.VS = m_fullscreenVS;
            pso.PS = m_blitPS;
            pso.bindingLayouts = { m_blitLayout };
            pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::None;
            pso.renderState.depthStencilState.depthTestEnable = false;
            pso.renderState.depthStencilState.depthWriteEnable = false;
            m_blitPipeline = m_device->createGraphicsPipeline(pso, fbi);
            m_blitCachedFormat = dstDesc.format;
        }
        if (!m_blitBs) {
            m_blitBs = m_device->createBindingSet(
                nvrhi::BindingSetDesc()
                    .addItem(nvrhi::BindingSetItem::Sampler(0, m_linearClampSampler))
                    .addItem(nvrhi::BindingSetItem::Texture_SRV(1, m_ldrColorTex)),
                m_blitLayout
            );
        }

        nvrhi::GraphicsState st;
        st.pipeline = m_blitPipeline;
        st.framebuffer = fb;
        st.bindings = { m_blitBs };
        st.viewport.addViewportAndScissorRect(nvrhi::Viewport(static_cast<float>(dstDesc.width), static_cast<float>(dstDesc.height)));
        cmd->setGraphicsState(st);
        cmd->draw(nvrhi::DrawArguments().setVertexCount(3));
    }
    cmd->close();
    m_device->executeCommandList(cmd);
}

bool SceneRenderer::ReadbackOutputRGBA8(ImageDataRGBA8& outImage) {
    if (!m_context || !m_ldrColorTex) return false;
    return m_context->ReadbackTextureRGBA8(m_ldrColorTex, outImage);
}

bool SceneRenderer::CaptureViewportToPng(const std::string& path) {
    if (!m_context || !m_ldrColorTex) return false;
    return m_context->SaveTextureToPng(m_ldrColorTex, path);
}

void SceneRenderer::Shutdown() {
    if (!m_initialized) return;
    if (m_device) m_device->waitForIdle();

    m_ibl = IblResources{};
    m_iblBaker.Shutdown();

    m_backBufferFbs.clear();
    m_uiBsCache.clear();
    m_particleBsCache.clear();
    m_terrainBsCache.clear();
    m_objectBsCache.clear();
    m_instanceBufferCache.clear();
    m_morphWeightsCache.clear();
    m_meshCache.clear();
    m_textureCache.clear();
    m_skyboxCube = GpuMesh{};

    m_renderCmd = nullptr;
    m_blitCmd = nullptr;
    m_debugBs = nullptr;
    m_blitBs = nullptr;
    m_tonemapBs = nullptr;
    m_bloomBlurVBs = nullptr;
    m_bloomBlurHBs = nullptr;
    m_bloomExtractBs = nullptr;
    m_skyboxBs = nullptr;
    m_pbrSceneBs = nullptr;
    m_blurBs = nullptr;
    m_ssaoBs = nullptr;
    m_depthNormalBs = nullptr;
    m_shadowBs = nullptr;

    m_uiVertexBuffer = nullptr;
    m_particleVertexBuffer = nullptr;
    m_debugVertexBuffer = nullptr;
    m_debugUbo = nullptr;
    m_uiUbo = nullptr;
    m_particleUbo = nullptr;
    m_tonemapUbo = nullptr;
    m_bloomUbo = nullptr;
    m_skyboxUbo = nullptr;
    m_blurUbo = nullptr;
    m_ssaoUbo = nullptr;
    m_sceneUbo = nullptr;
    m_objectUbo = nullptr;
    m_terrainUbo = nullptr;
    m_depthNormalUbo = nullptr;
    m_boneUbo = nullptr;
    m_shadowUbo = nullptr;

    m_debugOverlayPipeline = nullptr;
    m_debugDepthPipeline = nullptr;
    m_debugLayout = nullptr;
    m_uiPipeline = nullptr;
    m_uiLayout = nullptr;
    m_particleAddPipeline = nullptr;
    m_particleAlphaPipeline = nullptr;
    m_particleLayout = nullptr;
    m_blitPipeline = nullptr;
    m_blitLayout = nullptr;
    m_blitCachedFormat = nvrhi::Format::UNKNOWN;
    m_blitPS = nullptr;
    m_fullscreenVS = nullptr;
    m_tonemapPipeline = nullptr;
    m_tonemapLayout = nullptr;
    m_bloomPipeline = nullptr;
    m_bloomLayout = nullptr;
    m_skyboxPipeline = nullptr;
    m_skyboxLayout = nullptr;
    m_pbrBlendPipeline = nullptr;
    m_pbrDoubleSidedPipeline = nullptr;
    m_pbrOpaquePipeline = nullptr;
    m_outlinePipeline = nullptr;
    m_instancedPbrBlendPipeline = nullptr;
    m_instancedPbrDoubleSidedPipeline = nullptr;
    m_instancedPbrOpaquePipeline = nullptr;
    m_terrainPipeline = nullptr;
    m_terrainObjectLayout = nullptr;
    m_pbrObjectLayout = nullptr;
    m_pbrSceneLayout = nullptr;
    m_ssaoBlurPipeline = nullptr;
    m_ssaoPipeline = nullptr;
    m_ssaoBlurLayout = nullptr;
    m_ssaoLayout = nullptr;
    m_depthNormalPipeline = nullptr;
    m_instancedDepthNormalPipeline = nullptr;
    m_depthNormalLayout = nullptr;
    m_shadowPipeline = nullptr;
    m_instancedShadowPipeline = nullptr;
    m_shadowLayout = nullptr;
    m_uiInputLayout = nullptr;
    m_particleInputLayout = nullptr;
    m_debugInputLayout = nullptr;
    m_posOnlyInputLayout = nullptr;
    m_instancedInputLayout = nullptr;
    m_meshInputLayout = nullptr;

    m_ldrFb = nullptr;
    m_bloomFbB = nullptr;
    m_bloomFbA = nullptr;
    m_hdrFb = nullptr;
    m_ssaoBlurFb = nullptr;
    m_ssaoRawFb = nullptr;
    m_depthNormalFb = nullptr;
    m_shadowFb = nullptr;

    m_ldrColorTex = nullptr;
    m_bloomTexB = nullptr;
    m_bloomTexA = nullptr;
    m_hdrColorTex = nullptr;
    m_ssaoBlurTex = nullptr;
    m_ssaoRawTex = nullptr;
    m_mainDepthTex = nullptr;
    m_viewNormalTex = nullptr;
    m_shadowDepthTex = nullptr;

    m_ssaoNoiseTex = nullptr;
    m_blackTex = nullptr;
    m_flatNormalTex = nullptr;
    m_whiteTex = nullptr;
    m_shadowSampler = nullptr;
    m_nearestRepeatSampler = nullptr;
    m_linearRepeatSampler = nullptr;
    m_linearClampSampler = nullptr;

    m_device = nullptr;
    m_context = nullptr;
    m_assets = nullptr;
    m_initialized = false;
}

} // namespace vipterra
