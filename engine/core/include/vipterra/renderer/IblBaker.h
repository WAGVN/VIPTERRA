#pragma once
/**
 * @file IblBaker.h
 * @brief Poly Haven HDRI -> Split-Sum IBL 资源 GPU 预计算烘焙器
 * @details
 *  输入等距柱状投影 HDR 图像，在 GPU 上一次性烘焙出 4 张核心纹理：
 *   1. envCubemap     (512x512, RGBA16F, 天空盒显示)
 *   2. irradianceMap  (32x32,   RGBA16F, 漫反射半球辐照度)
 *   3. prefilterMap   (128x128, RGBA16F, 5 级粗糙度 Mipmap)
 *   4. brdfLut        (256x256, RG16F,   Split-Sum 镜面反射查找表)
 */

#include "vipterra/asset/AssetTypes.h"

#include <nvrhi/nvrhi.h>
#include <string>

namespace vipterra {

struct IblResources {
    nvrhi::TextureHandle envCubemap;
    nvrhi::TextureHandle irradianceMap;
    nvrhi::TextureHandle prefilterMap;
    nvrhi::TextureHandle brdfLut;
    std::string sourceHdriPath;
    bool valid = false;
};

class IblBaker {
public:
    bool Initialize(nvrhi::IDevice* device);
    void Shutdown();

    /// 根据 HDR 图像数据在 GPU 端烘焙完整 IBL 贴图集合
    bool BakeFromHdri(const ImageDataRGBA32F& hdriImage, const std::string& sourcePath, IblResources& outResources);

    /// 生成极简中性色默认 IBL（在尚未指定 HDRI 时保证 PBR 渲染管线正常输出）
    bool BakeFallback(IblResources& outResources);

    /// 独立获取/生成 Split-Sum BRDF LUT
    nvrhi::TextureHandle GetOrCreateBrdfLut();

private:
    bool CreatePipelines();

    nvrhi::IDevice* m_device = nullptr;
    nvrhi::SamplerHandle m_linearClampSampler;
    nvrhi::BufferHandle m_cubeVertexBuffer;
    nvrhi::BufferHandle m_cubeIndexBuffer;
    nvrhi::BufferHandle m_cubeUbo;
    nvrhi::InputLayoutHandle m_cubeInputLayout;

    nvrhi::BindingLayoutHandle m_cubeBindingLayout;
    nvrhi::GraphicsPipelineHandle m_equirectPipeline;
    nvrhi::GraphicsPipelineHandle m_irradiancePipeline;
    nvrhi::GraphicsPipelineHandle m_prefilterPipeline;

    nvrhi::GraphicsPipelineHandle m_brdfLutPipeline;
    nvrhi::TextureHandle m_brdfLut;
    bool m_initialized = false;
};

} // namespace vipterra
