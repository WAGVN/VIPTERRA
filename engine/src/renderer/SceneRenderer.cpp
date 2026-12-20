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
    Mat4 lightViewProj;
    Vec4 cameraPos;
    Vec4 renderFlags;
    Vec4 shadowParams;
    Vec4 screenParams;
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
};

struct SkyboxUboData {
    Mat4 viewNoTranslation;
    Mat4 proj;
    Vec4 params;
};

struct TonemapUboData {
    Vec4 params;
};

struct DebugUboData {
    Mat4 viewProj;
};

struct DrawItem {
    Entity entity;
    const MeshRendererComponent* mr = nullptr;
    const TransformComponent* tf = nullptr;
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
        VIPTERRA_LOG_ERROR("SceneRenderer", "IblBaker 初始化失败");
        return false;
    }

    // 默认优先加载内置原创晨昏 HDRI，缺失或失败时退回程序化保底天空
    const std::string defaultHdri = "assets/hdri/monument_twilight.hdr";
    bool iblReady = false;
    if (FileSystem::Exists(FileSystem::ResolveAssetPath(defaultHdri))) {
        iblReady = LoadHdriEnvironment(defaultHdri);
    }
    if (!iblReady) {
        m_iblBaker.BakeFallback(m_ibl);
    }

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
    VIPTERRA_LOG_INFO("SceneRenderer", "PBR 渲染管线初始化完成 (", m_width, "x", m_height, ")");
    return true;
}

bool SceneRenderer::CreateSamplersAndDefaults() {
    m_linearClampSampler = m_device->createSampler(
        nvrhi::SamplerDesc().setAllFilters(true).setAllAddressModes(nvrhi::SamplerAddressMode::ClampToEdge)
    );
    m_linearRepeatSampler = m_device->createSampler(
        nvrhi::SamplerDesc().setAllFilters(true).setAllAddressModes(nvrhi::SamplerAddressMode::Repeat).setMaxAnisotropy(8.0f)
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

    m_shadowUbo = makeVolatileUbo(sizeof(ShadowUboData), "ShadowUBO", 2048);
    m_depthNormalUbo = makeVolatileUbo(sizeof(DepthNormalUboData), "DepthNormalUBO", 2048);
    m_objectUbo = makeVolatileUbo(sizeof(ObjectUboData), "ObjectUBO", 2048);
    m_sceneUbo = makeVolatileUbo(sizeof(SceneUboData), "SceneUBO");
    m_ssaoUbo = makeVolatileUbo(sizeof(SsaoUboData), "SsaoUBO");
    m_blurUbo = makeVolatileUbo(sizeof(BlurUboData), "BlurUBO");
    m_skyboxUbo = makeVolatileUbo(sizeof(SkyboxUboData), "SkyboxUBO");
    m_tonemapUbo = makeVolatileUbo(sizeof(TonemapUboData), "TonemapUBO");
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
    auto shadowVS = ShaderCompiler::CreateShaderFromFile(m_device, "assets/shaders/shadow_depth.vert", ShaderStage::Vertex);
    auto shadowPS = ShaderCompiler::CreateShaderFromFile(m_device, "assets/shaders/shadow_depth.frag", ShaderStage::Fragment);
    auto dnVS     = ShaderCompiler::CreateShaderFromFile(m_device, "assets/shaders/depth_normal.vert", ShaderStage::Vertex);
    auto dnPS     = ShaderCompiler::CreateShaderFromFile(m_device, "assets/shaders/depth_normal.frag", ShaderStage::Fragment);
    auto fsVS     = ShaderCompiler::CreateShaderFromFile(m_device, "assets/shaders/fullscreen.vert", ShaderStage::Vertex);
    auto ssaoPS   = ShaderCompiler::CreateShaderFromFile(m_device, "assets/shaders/ssao.frag", ShaderStage::Fragment);
    auto blurPS   = ShaderCompiler::CreateShaderFromFile(m_device, "assets/shaders/ssao_blur.frag", ShaderStage::Fragment);
    auto pbrVS    = ShaderCompiler::CreateShaderFromFile(m_device, "assets/shaders/pbr_forward.vert", ShaderStage::Vertex);
    auto pbrPS    = ShaderCompiler::CreateShaderFromFile(m_device, "assets/shaders/pbr_forward.frag", ShaderStage::Fragment);
    auto skyVS    = ShaderCompiler::CreateShaderFromFile(m_device, "assets/shaders/skybox.vert", ShaderStage::Vertex);
    auto skyPS    = ShaderCompiler::CreateShaderFromFile(m_device, "assets/shaders/skybox.frag", ShaderStage::Fragment);
    auto tmPS     = ShaderCompiler::CreateShaderFromFile(m_device, "assets/shaders/tonemap.frag", ShaderStage::Fragment);
    auto dbgVS    = ShaderCompiler::CreateShaderFromFile(m_device, "assets/shaders/debug_line.vert", ShaderStage::Vertex);
    auto dbgPS    = ShaderCompiler::CreateShaderFromFile(m_device, "assets/shaders/debug_line.frag", ShaderStage::Fragment);

    if (!shadowVS || !shadowPS || !dnVS || !dnPS || !fsVS || !ssaoPS || !blurPS ||
        !pbrVS || !pbrPS || !skyVS || !skyPS || !tmPS || !dbgVS || !dbgPS) {
        VIPTERRA_LOG_ERROR("SceneRenderer", "一个或多个核心着色器编译失败");
        return false;
    }

    m_fullscreenVS = fsVS;
    m_tonemapPS = tmPS;

    // 标准 PBR 顶点输入布局
    nvrhi::VertexAttributeDesc meshAttrs[4]{};
    meshAttrs[0].setName("POSITION").setFormat(nvrhi::Format::RGB32_FLOAT).setOffset(offsetof(Vertex, position)).setElementStride(sizeof(Vertex));
    meshAttrs[1].setName("NORMAL").setFormat(nvrhi::Format::RGB32_FLOAT).setOffset(offsetof(Vertex, normal)).setElementStride(sizeof(Vertex));
    meshAttrs[2].setName("TEXCOORD").setFormat(nvrhi::Format::RG32_FLOAT).setOffset(offsetof(Vertex, texCoord)).setElementStride(sizeof(Vertex));
    meshAttrs[3].setName("TANGENT").setFormat(nvrhi::Format::RGBA32_FLOAT).setOffset(offsetof(Vertex, tangent)).setElementStride(sizeof(Vertex));
    m_meshInputLayout = m_device->createInputLayout(meshAttrs, 4);

    nvrhi::VertexAttributeDesc dbgAttrs[2]{};
    dbgAttrs[0].setName("POSITION").setFormat(nvrhi::Format::RGB32_FLOAT).setOffset(offsetof(DebugVertex, position)).setElementStride(sizeof(DebugVertex));
    dbgAttrs[1].setName("COLOR").setFormat(nvrhi::Format::RGBA32_FLOAT).setOffset(offsetof(DebugVertex, color)).setElementStride(sizeof(DebugVertex));
    m_debugInputLayout = m_device->createInputLayout(dbgAttrs, 2);

    // 1. Shadow Pass
    m_shadowLayout = m_device->createBindingLayout(
        nvrhi::BindingLayoutDesc()
            .setVisibility(nvrhi::ShaderType::Vertex)
            .setRegisterSpaceAndDescriptorSet(0)
            .setBindingOffsets(ZeroVulkanBindingOffsets())
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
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
    }

    // 2. Depth-Normal Prepass
    m_depthNormalLayout = m_device->createBindingLayout(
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
        pso.inputLayout = m_meshInputLayout;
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

    // 6. ToneMapping Pass
    m_tonemapLayout = m_device->createBindingLayout(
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

    // UBO 独占型 BindingSet 仅需创建一次（配合 VolatileConstantBuffer 动态偏移每帧零分配复用）
    m_shadowBs = m_device->createBindingSet(
        nvrhi::BindingSetDesc().addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_shadowUbo)),
        m_shadowLayout
    );
    m_depthNormalBs = m_device->createBindingSet(
        nvrhi::BindingSetDesc().addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_depthNormalUbo)),
        m_depthNormalLayout
    );
    m_debugBs = m_device->createBindingSet(
        nvrhi::BindingSetDesc().addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_debugUbo)),
        m_debugLayout
    );

    return m_shadowPipeline && m_depthNormalPipeline && m_ssaoPipeline && m_ssaoBlurPipeline &&
           m_pbrOpaquePipeline && m_skyboxPipeline && m_tonemapPipeline && m_debugOverlayPipeline &&
           m_shadowBs && m_depthNormalBs && m_debugBs;
}

void SceneRenderer::ClearBackBufferCache() {
    m_backBufferFbs.clear();
}

void SceneRenderer::InvalidatePassBindingSets() {
    m_ssaoBs = nullptr;
    m_blurBs = nullptr;
    m_pbrSceneBs = nullptr;
    m_skyboxBs = nullptr;
    m_tonemapBs = nullptr;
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

    m_depthNormalFb = m_device->createFramebuffer(
        nvrhi::FramebufferDesc().addColorAttachment(m_viewNormalTex).setDepthAttachment(m_mainDepthTex)
    );
    m_ssaoRawFb  = m_device->createFramebuffer(nvrhi::FramebufferDesc().addColorAttachment(m_ssaoRawTex));
    m_ssaoBlurFb = m_device->createFramebuffer(nvrhi::FramebufferDesc().addColorAttachment(m_ssaoBlurTex));
    m_hdrFb      = m_device->createFramebuffer(
        nvrhi::FramebufferDesc().addColorAttachment(m_hdrColorTex).setDepthAttachment(m_mainDepthTex)
    );
    m_ldrFb      = m_device->createFramebuffer(nvrhi::FramebufferDesc().addColorAttachment(m_ldrColorTex));

    return m_hdrFb && m_ldrFb && m_depthNormalFb && m_ssaoRawFb && m_ssaoBlurFb;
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
        VIPTERRA_LOG_WARN("SceneRenderer", "加载 HDRI 失败，保留当前环境: ", hdriPath);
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

void SceneRenderer::RenderScene(World& world, const CameraViewOverride* cameraOverride, DebugDraw* debugDraw) {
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

    // 构建方向光正交阴影投影矩阵（带 Texel Snapping 抗闪烁）
    const float orthoHalf = m_settings.shadowOrthoSize;
    Mat4 lightView = glm::lookAtRH(-shadowLightDir * 25.0f, Vec3(0.0f), Vec3(0.0f, 1.0f, 0.0f));
    Mat4 lightProj = BuildVulkanOrtho(-orthoHalf, orthoHalf, -orthoHalf, orthoHalf, 0.5f, 80.0f);
    Mat4 lightViewProj = lightProj * lightView;
    {
        Vec4 shadowOrigin = lightViewProj * Vec4(0, 0, 0, 1);
        shadowOrigin *= static_cast<float>(m_shadowResolution) * 0.5f;
        const Vec4 rounded = glm::round(shadowOrigin);
        Vec4 offset = (rounded - shadowOrigin) * (2.0f / static_cast<float>(m_shadowResolution));
        lightViewProj[3][0] += offset.x;
        lightViewProj[3][1] += offset.y;
    }

    // 3. 收集并分类可见网格（不透明 vs 透明）
    std::vector<DrawItem> opaqueItems;
    std::vector<DrawItem> blendItems;
    for (Entity e : world.View<TransformComponent, MeshRendererComponent>()) {
        const auto* tag = world.GetComponent<TagComponent>(e);
        if (tag && !tag->active) continue;
        const auto* mr = world.GetComponent<MeshRendererComponent>(e);
        if (!mr->visible) continue;
        const auto* tf = world.GetComponent<TransformComponent>(e);
        const float d2 = glm::length2(tf->GetWorldPosition() - camPos);
        if (mr->material.alphaMode == AlphaMode::Blend) {
            blendItems.push_back({e, mr, tf, d2});
        } else {
            opaqueItems.push_back({e, mr, tf, d2});
        }
    }
    std::sort(blendItems.begin(), blendItems.end(), [](const DrawItem& a, const DrawItem& b) {
        return a.distSqToCamera > b.distSqToCamera;
    });
    m_stats.visibleMeshCount = static_cast<std::uint32_t>(opaqueItems.size() + blendItems.size());

    // 提前确保所有引用网格与纹理均已上传 GPU（避免在录制主 CommandList 期间嵌套提交）
    for (const auto& item : opaqueItems) {
        GetOrUploadMesh(item.mr->meshPath, item.mr->primitive);
        GetOrUploadTexture(item.mr->material.baseColorTexture, true);
        GetOrUploadTexture(item.mr->material.normalTexture, false, true);
        GetOrUploadTexture(item.mr->material.metallicRoughnessTexture, false);
        GetOrUploadTexture(item.mr->material.occlusionTexture, false);
        GetOrUploadTexture(item.mr->material.emissiveTexture, true);
    }
    for (const auto& item : blendItems) {
        GetOrUploadMesh(item.mr->meshPath, item.mr->primitive);
        GetOrUploadTexture(item.mr->material.baseColorTexture, true);
        GetOrUploadTexture(item.mr->material.normalTexture, false, true);
        GetOrUploadTexture(item.mr->material.metallicRoughnessTexture, false);
        GetOrUploadTexture(item.mr->material.occlusionTexture, false);
        GetOrUploadTexture(item.mr->material.emissiveTexture, true);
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
                .addItem(nvrhi::BindingSetItem::Texture_SRV(8, m_ssaoBlurTex)),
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
    if (!m_tonemapBs) {
        m_tonemapBs = m_device->createBindingSet(
            nvrhi::BindingSetDesc()
                .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_tonemapUbo))
                .addItem(nvrhi::BindingSetItem::Sampler(1, m_linearClampSampler))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(2, m_hdrColorTex)),
            m_tonemapLayout
        );
    }

    // 复用主命令列表录制本帧完整渲染管线命令
    if (!m_renderCmd) m_renderCmd = m_device->createCommandList();
    nvrhi::CommandListHandle cmd = m_renderCmd;
    cmd->open();

    // -------------------------------------------------------------------------
    // Pass 1：方向光软阴影贴图（Shadow Map）
    // -------------------------------------------------------------------------
    cmd->clearDepthStencilTexture(m_shadowDepthTex, nvrhi::AllSubresources, true, 1.0f, false, 0);
    if (m_settings.enableShadows && hasShadowLight) {
        for (const auto& item : opaqueItems) {
            if (!item.mr->castShadows) continue;
            const GpuMesh* mesh = GetOrUploadMesh(item.mr->meshPath, item.mr->primitive);
            if (!mesh) continue;

            ShadowUboData su{ lightViewProj, item.tf->worldMatrix };
            cmd->writeBuffer(m_shadowUbo, &su, sizeof(su));

            nvrhi::GraphicsState state;
            state.pipeline = m_shadowPipeline;
            state.framebuffer = m_shadowFb;
            state.bindings = { m_shadowBs };
            state.vertexBuffers = { { mesh->vertexBuffer, 0, 0 } };
            state.indexBuffer = { mesh->indexBuffer, nvrhi::Format::R32_UINT, 0 };
            state.viewport.addViewportAndScissorRect(nvrhi::Viewport(static_cast<float>(m_shadowResolution), static_cast<float>(m_shadowResolution)));
            cmd->setGraphicsState(state);

            nvrhi::DrawArguments args;
            args.vertexCount = mesh->indexCount;
            cmd->drawIndexed(args);
        }
    }

    // -------------------------------------------------------------------------
    // Pass 2：Depth-Normal Prepass（生成视图法线 + 深度供 SSAO 采样）
    // -------------------------------------------------------------------------
    cmd->clearTextureFloat(m_viewNormalTex, nvrhi::AllSubresources, nvrhi::Color(0.0f, 0.0f, 1.0f, 1.0f));
    cmd->clearDepthStencilTexture(m_mainDepthTex, nvrhi::AllSubresources, true, 1.0f, false, 0);
    for (const auto& item : opaqueItems) {
        const GpuMesh* mesh = GetOrUploadMesh(item.mr->meshPath, item.mr->primitive);
        if (!mesh) continue;

        const Mat4 mv = view * item.tf->worldMatrix;
        DepthNormalUboData dnu{ item.tf->worldMatrix, view, proj, glm::transpose(glm::inverse(mv)) };
        cmd->writeBuffer(m_depthNormalUbo, &dnu, sizeof(dnu));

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
    sceneData.lightViewProj = lightViewProj;
    sceneData.cameraPos = Vec4(camPos, m_settings.enableIBL ? envIntensity : 0.0f);
    sceneData.renderFlags = Vec4(
        (m_settings.enableShadows && hasShadowLight) ? 1.0f : 0.0f,
        m_settings.enableSSAO ? 1.0f : 0.0f,
        static_cast<float>(lightCount),
        m_settings.ssaoStrength
    );
    sceneData.shadowParams = Vec4(shadowBias, 0.02f, 1.0f / static_cast<float>(m_shadowResolution), envRotationRad);
    sceneData.screenParams = Vec4(1.0f / m_width, 1.0f / m_height, static_cast<float>(m_width), static_cast<float>(m_height));
    std::memcpy(sceneData.lights, gpuLights, sizeof(gpuLights));
    cmd->writeBuffer(m_sceneUbo, &sceneData, sizeof(sceneData));

    auto drawPbrList = [&](const std::vector<DrawItem>& list, bool isBlendPass) {
        for (const auto& item : list) {
            const GpuMesh* mesh = GetOrUploadMesh(item.mr->meshPath, item.mr->primitive);
            if (!mesh) continue;
            const auto& mat = item.mr->material;

            ObjectUboData obj{};
            obj.model = item.tf->worldMatrix;
            obj.normalMat = glm::transpose(glm::inverse(item.tf->worldMatrix));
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
                item.mr->receiveShadows ? 1.0f : 0.0f,
                0.0f
            );

            cmd->writeBuffer(m_objectUbo, &obj, sizeof(obj));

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
                        .addItem(nvrhi::BindingSetItem::Texture_SRV(5, tEmi)),
                    m_pbrObjectLayout
                );
            }

            nvrhi::GraphicsState state;
            if (isBlendPass) state.pipeline = m_pbrBlendPipeline;
            else state.pipeline = mat.doubleSided ? m_pbrDoubleSidedPipeline : m_pbrOpaquePipeline;

            state.framebuffer = m_hdrFb;
            state.bindings = { m_pbrSceneBs, objBs };
            state.vertexBuffers = { { mesh->vertexBuffer, 0, 0 } };
            state.indexBuffer = { mesh->indexBuffer, nvrhi::Format::R32_UINT, 0 };
            state.viewport.addViewportAndScissorRect(nvrhi::Viewport(static_cast<float>(m_width), static_cast<float>(m_height)));
            cmd->setGraphicsState(state);

            nvrhi::DrawArguments args;
            args.vertexCount = mesh->indexCount;
            cmd->drawIndexed(args);

            ++m_stats.drawCalls;
            m_stats.triangleCount += mesh->indexCount / 3;
        }
    };

    drawPbrList(opaqueItems, false);

    // -------------------------------------------------------------------------
    // Pass 5A：环境天空盒（仅填充 depth == 1.0 的背景像素）
    // -------------------------------------------------------------------------
    if (drawSkybox && m_ibl.envCubemap && m_skyboxBs) {
        SkyboxUboData sb{};
        sb.viewNoTranslation = Mat4(Mat3(view));
        sb.proj = proj;
        sb.params = Vec4(skyboxExposure, envRotationRad, 0.0f, 0.0f);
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
    // Pass 6：HDR -> LDR 色调映射与 Gamma 编码
    // -------------------------------------------------------------------------
    TonemapUboData tmData{ Vec4(m_settings.exposure, static_cast<float>(static_cast<int>(m_settings.tonemapMode)), m_settings.gamma, 0.0f) };
    cmd->writeBuffer(m_tonemapUbo, &tmData, sizeof(tmData));

    nvrhi::GraphicsState tmSt;
    tmSt.pipeline = m_tonemapPipeline;
    tmSt.framebuffer = m_ldrFb;
    tmSt.bindings = { m_tonemapBs };
    tmSt.viewport.addViewportAndScissorRect(nvrhi::Viewport(static_cast<float>(m_width), static_cast<float>(m_height)));
    cmd->setGraphicsState(tmSt);
    cmd->draw(nvrhi::DrawArguments().setVertexCount(3));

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
            pso.PS = m_tonemapPS;
            pso.bindingLayouts = { m_tonemapLayout };
            pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::None;
            pso.renderState.depthStencilState.depthTestEnable = false;
            pso.renderState.depthStencilState.depthWriteEnable = false;
            m_blitPipeline = m_device->createGraphicsPipeline(pso, fbi);
            m_blitCachedFormat = dstDesc.format;
        }
        if (!m_tonemapBs) {
            m_tonemapBs = m_device->createBindingSet(
                nvrhi::BindingSetDesc()
                    .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_tonemapUbo))
                    .addItem(nvrhi::BindingSetItem::Sampler(1, m_linearClampSampler))
                    .addItem(nvrhi::BindingSetItem::Texture_SRV(2, m_hdrColorTex)),
                m_tonemapLayout
            );
        }

        TonemapUboData tmData{ Vec4(m_settings.exposure, static_cast<float>(static_cast<int>(m_settings.tonemapMode)), m_settings.gamma, 0.0f) };
        cmd->writeBuffer(m_tonemapUbo, &tmData, sizeof(tmData));
        nvrhi::GraphicsState st;
        st.pipeline = m_blitPipeline;
        st.framebuffer = fb;
        st.bindings = { m_tonemapBs };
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
    m_objectBsCache.clear();
    m_meshCache.clear();
    m_textureCache.clear();
    m_skyboxCube = GpuMesh{};

    m_renderCmd = nullptr;
    m_blitCmd = nullptr;
    m_debugBs = nullptr;
    m_tonemapBs = nullptr;
    m_skyboxBs = nullptr;
    m_pbrSceneBs = nullptr;
    m_blurBs = nullptr;
    m_ssaoBs = nullptr;
    m_depthNormalBs = nullptr;
    m_shadowBs = nullptr;

    m_debugVertexBuffer = nullptr;
    m_debugUbo = nullptr;
    m_tonemapUbo = nullptr;
    m_skyboxUbo = nullptr;
    m_blurUbo = nullptr;
    m_ssaoUbo = nullptr;
    m_sceneUbo = nullptr;
    m_objectUbo = nullptr;
    m_depthNormalUbo = nullptr;
    m_shadowUbo = nullptr;

    m_debugOverlayPipeline = nullptr;
    m_debugDepthPipeline = nullptr;
    m_debugLayout = nullptr;
    m_blitPipeline = nullptr;
    m_blitCachedFormat = nvrhi::Format::UNKNOWN;
    m_tonemapPS = nullptr;
    m_fullscreenVS = nullptr;
    m_tonemapPipeline = nullptr;
    m_tonemapLayout = nullptr;
    m_skyboxPipeline = nullptr;
    m_skyboxLayout = nullptr;
    m_pbrBlendPipeline = nullptr;
    m_pbrDoubleSidedPipeline = nullptr;
    m_pbrOpaquePipeline = nullptr;
    m_pbrObjectLayout = nullptr;
    m_pbrSceneLayout = nullptr;
    m_ssaoBlurPipeline = nullptr;
    m_ssaoPipeline = nullptr;
    m_ssaoBlurLayout = nullptr;
    m_ssaoLayout = nullptr;
    m_depthNormalPipeline = nullptr;
    m_depthNormalLayout = nullptr;
    m_shadowPipeline = nullptr;
    m_shadowLayout = nullptr;
    m_debugInputLayout = nullptr;
    m_meshInputLayout = nullptr;

    m_ldrFb = nullptr;
    m_hdrFb = nullptr;
    m_ssaoBlurFb = nullptr;
    m_ssaoRawFb = nullptr;
    m_depthNormalFb = nullptr;
    m_shadowFb = nullptr;

    m_ldrColorTex = nullptr;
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
    m_linearRepeatSampler = nullptr;
    m_linearClampSampler = nullptr;

    m_device = nullptr;
    m_context = nullptr;
    m_assets = nullptr;
    m_initialized = false;
}

} // namespace vipterra
