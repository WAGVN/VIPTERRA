/**
 * @file test_rhi_shader.cpp
 * @brief NVRHI + Vulkan 上下文初始化、GPU->CPU 纹理回读与 glslang 编译单元测试
 */

#include <doctest/doctest.h>
#include "../TestSupport.h"

#include "vipterra/rhi/ShaderCompiler.h"
#include "vipterra/rhi/VulkanContext.h"

#include <nvrhi/utils.h>

using namespace vipterra;

TEST_CASE("RHI - glslang 编译正例与语法错误反例") {
    const std::string validVert = R"(
        #version 450
        layout(location = 0) in vec3 inPos;
        layout(location = 0) out vec3 outColor;
        void main() {
            gl_Position = vec4(inPos, 1.0);
            outColor = inPos * 0.5 + 0.5;
        }
    )";

    std::vector<std::uint32_t> spv;
    std::string err;
    REQUIRE(ShaderCompiler::CompileGlslToSpirv(validVert, ShaderStage::Vertex, "unit_valid.vert", spv, &err));
    CHECK(spv.size() > 10);
    CHECK(spv[0] == 0x07230203u); // SPIR-V 魔数

    const std::string badFrag = "#version 450\nvoid main() { invalid_symbol(); }";
    CHECK_FALSE(ShaderCompiler::CompileGlslToSpirv(badFrag, ShaderStage::Fragment, "unit_bad.frag", spv, &err));
    CHECK_FALSE(err.empty());
}

TEST_CASE("RHI - NVRHI Vulkan Headless 初始化与离屏 Clear 回读") {
    VulkanContext ctx;
    VulkanContextConfig cfg;
    cfg.headless = true;
    cfg.enableValidation = true;
    VIPTERRA_REQUIRE_VULKAN(ctx.Initialize(nullptr, cfg));
    CHECK_FALSE(ctx.GetGpuName().empty());

    nvrhi::IDevice* dev = ctx.GetDevice();
    REQUIRE(dev != nullptr);

    {
        nvrhi::TextureDesc td;
        td.width = 16;
        td.height = 16;
        td.format = nvrhi::Format::RGBA8_UNORM;
        td.isRenderTarget = true;
        td.initialState = nvrhi::ResourceStates::RenderTarget;
        td.keepInitialState = true;
        td.debugName = "TestClearRT";
        nvrhi::TextureHandle rt = dev->createTexture(td);
        REQUIRE(rt != nullptr);

        nvrhi::FramebufferHandle fb = dev->createFramebuffer(nvrhi::FramebufferDesc().addColorAttachment(rt));
        nvrhi::CommandListHandle cmd = dev->createCommandList();
        cmd->open();
        nvrhi::utils::ClearColorAttachment(cmd, fb, 0, nvrhi::Color(0.25f, 0.5f, 0.75f, 1.0f));
        cmd->close();
        dev->executeCommandList(cmd);
        dev->waitForIdle();

        ImageDataRGBA8 readback;
        REQUIRE(ctx.ReadbackTextureRGBA8(rt, readback));
        CHECK(readback.width == 16);
        CHECK(readback.height == 16);
        // 验证回读像素近似 (64, 128, 191, 255)
        CHECK(std::abs(static_cast<int>(readback.pixels[0]) - 64) <= 2);
        CHECK(std::abs(static_cast<int>(readback.pixels[1]) - 128) <= 2);
        CHECK(std::abs(static_cast<int>(readback.pixels[2]) - 191) <= 2);
        CHECK(readback.pixels[3] == 255);
        CHECK(ctx.GetValidationErrorCount() == 0);
    }

    ctx.Shutdown();
}
