/**
 * @file IblBaker.cpp
 * @brief Poly Haven HDRI -> Split-Sum IBL 资源 GPU 预计算烘焙实现
 */

#include "vipterra/renderer/IblBaker.h"
#include "vipterra/asset/ProceduralMesh.h"
#include "vipterra/core/Log.h"
#include "vipterra/rhi/ShaderCompiler.h"
#include "vipterra/rhi/VulkanContext.h"

#include <glm/gtc/matrix_transform.hpp>
#include <array>

namespace vipterra {

namespace {

struct CubePassUboData {
    Mat4 viewProj;
    Vec4 params;
};

// 生成立方体贴图 6 个面的标准观察矩阵（按 Vulkan +X,-X,+Y,-Y,+Z,-Z 顺序）
std::array<Mat4, 6> BuildCubeViewMatrices() {
    return {
        glm::lookAtRH(Vec3(0), Vec3( 1,  0,  0), Vec3(0, -1,  0)),
        glm::lookAtRH(Vec3(0), Vec3(-1,  0,  0), Vec3(0, -1,  0)),
        glm::lookAtRH(Vec3(0), Vec3( 0,  1,  0), Vec3(0,  0,  1)),
        glm::lookAtRH(Vec3(0), Vec3( 0, -1,  0), Vec3(0,  0, -1)),
        glm::lookAtRH(Vec3(0), Vec3( 0,  0,  1), Vec3(0, -1,  0)),
        glm::lookAtRH(Vec3(0), Vec3( 0,  0, -1), Vec3(0, -1,  0))
    };
}

} // namespace

bool IblBaker::Initialize(nvrhi::IDevice* device) {
    if (m_initialized) return true;
    m_device = device;
    if (!m_device) return false;

    m_linearClampSampler = m_device->createSampler(
        nvrhi::SamplerDesc()
            .setAllFilters(true)
            .setAllAddressModes(nvrhi::SamplerAddressMode::ClampToEdge)
    );

    // 上传单位立方体顶点与索引（仅取位置属性）
    MeshData cube = ProceduralMesh::CreateCube(2.0f);
    std::vector<Vec3> positions;
    positions.reserve(cube.vertices.size());
    for (const auto& v : cube.vertices) positions.push_back(v.position);

    nvrhi::BufferDesc vbDesc;
    vbDesc.byteSize = positions.size() * sizeof(Vec3);
    vbDesc.isVertexBuffer = true;
    vbDesc.initialState = nvrhi::ResourceStates::VertexBuffer;
    vbDesc.keepInitialState = true;
    vbDesc.debugName = "IblCubeVB";
    m_cubeVertexBuffer = m_device->createBuffer(vbDesc);

    nvrhi::BufferDesc ibDesc;
    ibDesc.byteSize = cube.indices.size() * sizeof(std::uint32_t);
    ibDesc.isIndexBuffer = true;
    ibDesc.initialState = nvrhi::ResourceStates::IndexBuffer;
    ibDesc.keepInitialState = true;
    ibDesc.debugName = "IblCubeIB";
    m_cubeIndexBuffer = m_device->createBuffer(ibDesc);

    nvrhi::BufferDesc uboDesc;
    uboDesc.byteSize = sizeof(CubePassUboData);
    uboDesc.isConstantBuffer = true;
    uboDesc.isVolatile = true;
    uboDesc.maxVersions = 128;
    uboDesc.debugName = "IblCubeUBO";
    m_cubeUbo = m_device->createBuffer(uboDesc);

    nvrhi::CommandListHandle cmd = m_device->createCommandList();
    cmd->open();
    cmd->writeBuffer(m_cubeVertexBuffer, positions.data(), vbDesc.byteSize);
    cmd->writeBuffer(m_cubeIndexBuffer, cube.indices.data(), ibDesc.byteSize);
    cmd->close();
    m_device->executeCommandList(cmd);

    if (!CreatePipelines()) {
        Shutdown();
        return false;
    }

    m_initialized = true;
    return true;
}

bool IblBaker::CreatePipelines() {
    auto cubeVert = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/equirect_to_cube.vert", ShaderStage::Vertex);
    auto equirectFrag = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/equirect_to_cube.frag", ShaderStage::Fragment);
    auto irradianceFrag = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/irradiance_conv.frag", ShaderStage::Fragment);
    auto prefilterFrag = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/prefilter_env.frag", ShaderStage::Fragment);
    auto fsVert = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/fullscreen.vert", ShaderStage::Vertex);
    auto brdfFrag = ShaderCompiler::CreateShaderFromFile(m_device, "engine://shaders/brdf_lut.frag", ShaderStage::Fragment);

    if (!cubeVert || !equirectFrag || !irradianceFrag || !prefilterFrag || !fsVert || !brdfFrag) {
        VIPTERRA_LOG_ERROR("IblBaker", "IBL shader compilation failed");
        return false;
    }

    nvrhi::VertexAttributeDesc attr;
    attr.name = "POSITION";
    attr.format = nvrhi::Format::RGB32_FLOAT;
    attr.bufferIndex = 0;
    attr.offset = 0;
    attr.elementStride = sizeof(Vec3);
    m_cubeInputLayout = m_device->createInputLayout(&attr, 1);

    m_cubeBindingLayout = m_device->createBindingLayout(
        nvrhi::BindingLayoutDesc()
            .setVisibility(nvrhi::ShaderType::All)
            .setRegisterSpaceAndDescriptorSet(0)
            .setBindingOffsets(ZeroVulkanBindingOffsets())
            .addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(0))
            .addItem(nvrhi::BindingLayoutItem::Sampler(1))
            .addItem(nvrhi::BindingLayoutItem::Texture_SRV(2))
    );

    auto createCubeFbSample = [&](nvrhi::Format fmt, std::uint32_t size) {
        nvrhi::TextureDesc td;
        td.width = size;
        td.height = size;
        td.format = fmt;
        td.isRenderTarget = true;
        td.dimension = nvrhi::TextureDimension::TextureCube;
        td.arraySize = 6;
        td.initialState = nvrhi::ResourceStates::RenderTarget;
        td.keepInitialState = true;
        return m_device->createTexture(td);
    };

    nvrhi::FramebufferInfo cubeFbInfo;
    cubeFbInfo.addColorFormat(nvrhi::Format::RGBA16_FLOAT);

    auto makeCubePso = [&](nvrhi::ShaderHandle frag) {
        nvrhi::GraphicsPipelineDesc pso;
        pso.VS = cubeVert;
        pso.PS = frag;
        pso.inputLayout = m_cubeInputLayout;
        pso.bindingLayouts = { m_cubeBindingLayout };
        pso.primType = nvrhi::PrimitiveType::TriangleList;
        pso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::None;
        pso.renderState.depthStencilState.depthTestEnable = false;
        pso.renderState.depthStencilState.depthWriteEnable = false;
        return m_device->createGraphicsPipeline(pso, cubeFbInfo);
    };

    m_equirectPipeline = makeCubePso(equirectFrag);
    m_irradiancePipeline = makeCubePso(irradianceFrag);
    m_prefilterPipeline = makeCubePso(prefilterFrag);

    nvrhi::FramebufferInfo brdfFbInfo;
    brdfFbInfo.addColorFormat(nvrhi::Format::RG16_FLOAT);
    nvrhi::GraphicsPipelineDesc brdfPso;
    brdfPso.VS = fsVert;
    brdfPso.PS = brdfFrag;
    brdfPso.primType = nvrhi::PrimitiveType::TriangleList;
    brdfPso.renderState.rasterState.cullMode = nvrhi::RasterCullMode::None;
    brdfPso.renderState.depthStencilState.depthTestEnable = false;
    brdfPso.renderState.depthStencilState.depthWriteEnable = false;
    m_brdfLutPipeline = m_device->createGraphicsPipeline(brdfPso, brdfFbInfo);

    (void)createCubeFbSample;
    return m_equirectPipeline && m_irradiancePipeline && m_prefilterPipeline && m_brdfLutPipeline;
}

nvrhi::TextureHandle IblBaker::GetOrCreateBrdfLut() {
    if (m_brdfLut) return m_brdfLut;
    if (!m_initialized) return nullptr;

    constexpr std::uint32_t kLutSize = 256;
    nvrhi::TextureDesc td;
    td.width = kLutSize;
    td.height = kLutSize;
    td.format = nvrhi::Format::RG16_FLOAT;
    td.isRenderTarget = true;
    td.isShaderResource = true;
    td.initialState = nvrhi::ResourceStates::ShaderResource;
    td.keepInitialState = true;
    td.debugName = "IBL_BRDF_LUT";
    m_brdfLut = m_device->createTexture(td);

    auto fb = m_device->createFramebuffer(nvrhi::FramebufferDesc().addColorAttachment(m_brdfLut));
    nvrhi::CommandListHandle cmd = m_device->createCommandList();
    cmd->open();
    nvrhi::GraphicsState state;
    state.pipeline = m_brdfLutPipeline;
    state.framebuffer = fb;
    state.viewport.addViewportAndScissorRect(nvrhi::Viewport(static_cast<float>(kLutSize), static_cast<float>(kLutSize)));
    cmd->setGraphicsState(state);
    nvrhi::DrawArguments args;
    args.vertexCount = 3;
    cmd->draw(args);
    cmd->close();
    m_device->executeCommandList(cmd);
    m_device->waitForIdle();
    return m_brdfLut;
}

bool IblBaker::BakeFromHdri(const ImageDataRGBA32F& hdriImage, const std::string& sourcePath, IblResources& outResources) {
    if (!m_initialized || !hdriImage.IsValid()) return false;

    // 1. 上传原始等距柱状 HDR 贴图
    nvrhi::TextureDesc eqDesc;
    eqDesc.width = static_cast<std::uint32_t>(hdriImage.width);
    eqDesc.height = static_cast<std::uint32_t>(hdriImage.height);
    eqDesc.format = nvrhi::Format::RGBA32_FLOAT;
    eqDesc.isShaderResource = true;
    eqDesc.initialState = nvrhi::ResourceStates::ShaderResource;
    eqDesc.keepInitialState = true;
    eqDesc.debugName = "IBL_EquirectSource";
    nvrhi::TextureHandle equirectTex = m_device->createTexture(eqDesc);

    // 2. 创建目标立方体贴图
    auto makeCubeTex = [&](std::uint32_t size, std::uint32_t mipLevels, const char* name) {
        nvrhi::TextureDesc td;
        td.width = size;
        td.height = size;
        td.mipLevels = mipLevels;
        td.arraySize = 6;
        td.dimension = nvrhi::TextureDimension::TextureCube;
        td.format = nvrhi::Format::RGBA16_FLOAT;
        td.isRenderTarget = true;
        td.isShaderResource = true;
        td.initialState = nvrhi::ResourceStates::ShaderResource;
        td.keepInitialState = true;
        td.debugName = name;
        return m_device->createTexture(td);
    };

    constexpr std::uint32_t kEnvSize = 512;
    constexpr std::uint32_t kIrrSize = 32;
    constexpr std::uint32_t kPreSize = 128;
    constexpr std::uint32_t kPreMips = 5;

    nvrhi::TextureHandle envCube = makeCubeTex(kEnvSize, 1, "IBL_EnvCube");
    nvrhi::TextureHandle irrCube = makeCubeTex(kIrrSize, 1, "IBL_IrradianceCube");
    nvrhi::TextureHandle preCube = makeCubeTex(kPreSize, kPreMips, "IBL_PrefilterCube");
    nvrhi::CommandListHandle cmd = m_device->createCommandList();
    if (!equirectTex || !envCube || !irrCube || !preCube || !cmd) {
        VIPTERRA_LOG_ERROR("IblBaker", "Failed to allocate GPU resources for IBL bake");
        return false;
    }

    // NVRHI Vulkan 后端启用了负视口高度（VKViewportWithDXCoords），此处翻转 proj[1][1] 使 6 个面的采样坐标系与 Vulkan Cubemap 一致
    Mat4 proj = glm::perspectiveRH_ZO(glm::radians(90.0f), 1.0f, 0.1f, 10.0f);
    proj[1][1] *= -1.0f;
    const auto views = BuildCubeViewMatrices();

    cmd->open();

    // 上传 HDRI 像素数据
    const std::size_t rowPitch = static_cast<std::size_t>(hdriImage.width) * 4 * sizeof(float);
    cmd->writeTexture(equirectTex, 0, 0, hdriImage.pixels.data(), rowPitch);

    auto renderCubeFaces = [&](nvrhi::GraphicsPipelineHandle pso, nvrhi::TextureHandle srcTex,
                               nvrhi::TextureHandle dstCube, std::uint32_t mip, std::uint32_t size, float roughness) {
        nvrhi::BindingSetHandle bs = m_device->createBindingSet(
            nvrhi::BindingSetDesc()
                .addItem(nvrhi::BindingSetItem::ConstantBuffer(0, m_cubeUbo))
                .addItem(nvrhi::BindingSetItem::Sampler(1, m_linearClampSampler))
                .addItem(nvrhi::BindingSetItem::Texture_SRV(2, srcTex)),
            m_cubeBindingLayout
        );

        for (std::uint32_t face = 0; face < 6; ++face) {
            CubePassUboData uboData;
            uboData.viewProj = proj * views[face];
            uboData.params = Vec4(roughness, 0.0f, 0.0f, 0.0f);
            cmd->writeBuffer(m_cubeUbo, &uboData, sizeof(uboData));

            nvrhi::TextureSubresourceSet slice(mip, 1, face, 1);
            auto fb = m_device->createFramebuffer(nvrhi::FramebufferDesc().addColorAttachment(dstCube, slice));

            nvrhi::GraphicsState state;
            state.pipeline = pso;
            state.framebuffer = fb;
            state.bindings = { bs };
            state.vertexBuffers = { { m_cubeVertexBuffer, 0, 0 } };
            state.indexBuffer = { m_cubeIndexBuffer, nvrhi::Format::R32_UINT, 0 };
            state.viewport.addViewportAndScissorRect(nvrhi::Viewport(static_cast<float>(size), static_cast<float>(size)));
            cmd->setGraphicsState(state);

            nvrhi::DrawArguments args;
            args.vertexCount = 36;
            cmd->drawIndexed(args);
        }
    };

    // Pass 1：Equirectangular HDR -> Env Cubemap
    renderCubeFaces(m_equirectPipeline, equirectTex, envCube, 0, kEnvSize, 0.0f);
    // Pass 2：Env Cubemap -> Diffuse Irradiance Cubemap
    renderCubeFaces(m_irradiancePipeline, envCube, irrCube, 0, kIrrSize, 0.0f);
    // Pass 3：Env Cubemap -> Specular Prefilter Cubemap (5 级粗糙度 Mip)
    for (std::uint32_t mip = 0; mip < kPreMips; ++mip) {
        const std::uint32_t mipSize = std::max(1u, kPreSize >> mip);
        const float roughness = static_cast<float>(mip) / static_cast<float>(kPreMips - 1);
        renderCubeFaces(m_prefilterPipeline, envCube, preCube, mip, mipSize, roughness);
    }

    // Pass 4：合并 BRDF LUT 到同一命令列表与 waitForIdle，避免多余提交与二次 GPU 同步等待
    if (!m_brdfLut) {
        constexpr std::uint32_t kLutSize = 256;
        nvrhi::TextureDesc td;
        td.width = kLutSize;
        td.height = kLutSize;
        td.format = nvrhi::Format::RG16_FLOAT;
        td.isRenderTarget = true;
        td.isShaderResource = true;
        td.initialState = nvrhi::ResourceStates::ShaderResource;
        td.keepInitialState = true;
        td.debugName = "IBL_BRDF_LUT";
        m_brdfLut = m_device->createTexture(td);
        if (!m_brdfLut) return false;

        auto brdfFb = m_device->createFramebuffer(nvrhi::FramebufferDesc().addColorAttachment(m_brdfLut));
        nvrhi::GraphicsState brdfState;
        brdfState.pipeline = m_brdfLutPipeline;
        brdfState.framebuffer = brdfFb;
        brdfState.viewport.addViewportAndScissorRect(nvrhi::Viewport(static_cast<float>(kLutSize), static_cast<float>(kLutSize)));
        cmd->setGraphicsState(brdfState);
        nvrhi::DrawArguments brdfArgs;
        brdfArgs.vertexCount = 3;
        cmd->draw(brdfArgs);
    }

    cmd->close();
    m_device->executeCommandList(cmd);
    m_device->waitForIdle();

    outResources.envCubemap = envCube;
    outResources.irradianceMap = irrCube;
    outResources.prefilterMap = preCube;
    outResources.brdfLut = m_brdfLut;
    outResources.sourceHdriPath = sourcePath;
    outResources.valid = (outResources.envCubemap && outResources.irradianceMap && outResources.prefilterMap && outResources.brdfLut);

    VIPTERRA_LOG_INFO("IblBaker", "IBL precompute finished: ", sourcePath,
                      " (Env=512x512, Irradiance=32x32, Prefilter=128x128x5, BRDF_LUT=256x256)");
    return outResources.valid;
}

bool IblBaker::BakeFallback(IblResources& outResources) {
    // 构造柔和天空-地面渐变 HDR 图作为无 HDRI 时的保底照明
    ImageDataRGBA32F img;
    img.width = 64;
    img.height = 32;
    img.pixels.resize(static_cast<std::size_t>(img.width) * img.height * 4);
    for (int y = 0; y < img.height; ++y) {
        const float v = static_cast<float>(y) / static_cast<float>(img.height - 1);
        const Vec3 col = glm::mix(Vec3(0.45f, 0.58f, 0.85f), Vec3(0.18f, 0.16f, 0.14f), v);
        for (int x = 0; x < img.width; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * img.width + x) * 4;
            img.pixels[i + 0] = col.r;
            img.pixels[i + 1] = col.g;
            img.pixels[i + 2] = col.b;
            img.pixels[i + 3] = 1.0f;
        }
    }
    return BakeFromHdri(img, "builtin://fallback_sky", outResources);
}

void IblBaker::Shutdown() {
    m_brdfLut = nullptr;
    m_brdfLutPipeline = nullptr;
    m_prefilterPipeline = nullptr;
    m_irradiancePipeline = nullptr;
    m_equirectPipeline = nullptr;
    m_cubeBindingLayout = nullptr;
    m_cubeInputLayout = nullptr;
    m_cubeUbo = nullptr;
    m_cubeIndexBuffer = nullptr;
    m_cubeVertexBuffer = nullptr;
    m_linearClampSampler = nullptr;
    m_device = nullptr;
    m_initialized = false;
}

} // namespace vipterra
