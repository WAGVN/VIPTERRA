#pragma once
/**
 * @file UiCanvas.h
 * @brief 运行期零 ImGui 依赖的纯核心 NVRHI 2D UI/HUD 渲染画布
 * @details
 *  专为纯发布态游戏运行时（vipterra_runtime）与 Lua HUD 脚本设计：
 *   - 屏幕像素坐标系（左上角 (0, 0)，右下角 (width, height)）；
 *   - 支持实心矩形、边框矩形、旋转纹理精灵（小地图/罗盘/倍镜/道具图标）、Adobe 九宫格面板（9-Slice）、
 *     血条/能量条进度控件、动态扩散布准星、自定义裁剪栈（ClipRect）与点击命中检测（HitTestRect）；
 *   - 内置免外部依赖 8×8 点阵 ASCII 字体图集，同时支持加载 Adobe/BMFont JSON 字体图集（含中文与自定义美术字）。
 */

#include "vipterra/asset/AssetManager.h"
#include "vipterra/core/Types.h"

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace vipterra {

class SceneRenderer;
struct DynamicTtfFont;

struct UiVertex {
    Vec2 posPx{0.0f};
    Vec2 uv{0.0f};
    Vec4 color{1.0f};
};

struct UiDrawBatch {
    std::string textureKey; // 空字符串表示纯色几何图元
    bool nearestFilter = false;
    bool alphaOnly = false;
    Vec4 clipRect{0.0f, 0.0f, 1e6f, 1e6f}; // x, y, w, h
    std::vector<UiVertex> vertices;
};

struct UiDrawRange {
    std::string textureKey;
    bool nearestFilter = false;
    bool alphaOnly = false;
    Vec4 clipRect{0.0f, 0.0f, 1e6f, 1e6f};
    std::uint32_t firstVertex = 0;
    std::uint32_t vertexCount = 0;
};

struct BitmapGlyph {
    float x = 0, y = 0, w = 0, h = 0;
    float xOffset = 0, yOffset = 0, xAdvance = 8;
};

struct BitmapFont {
    std::string textureKey;
    int texWidth = 128;
    int texHeight = 64;
    float lineHeight = 8.0f;
    bool nearestFilter = true;
    bool alphaOnly = false;
    std::unordered_map<std::uint32_t, BitmapGlyph> glyphs;
};

class UiCanvas {
public:
    UiCanvas();

    /// 开始一帧 2D HUD 录制（清空上帧图元并更新逻辑像素屏幕尺寸）
    void BeginFrame(float screenWidth, float screenHeight);

    /// 注册内置 8×8 ASCII 点阵字体图集纹理至 AssetManager
    void EnsureBuiltinFontRegistered(AssetManager& assets);

    /// 加载 BMFont JSON 字体描述（含 texture、lineHeight、glyphs 表，支持 Unicode 中文 HUD）
    bool LoadBitmapFont(const std::string& fontId, const std::string& jsonPath, AssetManager& assets);

    /// 加载 TrueType/OpenType (.ttf/.ttc) 动态字体（按需光栅化任意 Unicode / 中日韩字形图集）
    bool LoadTrueTypeFont(
        const std::string& fontId,
        const std::string& fontPath,
        float bakedPixelHeight = 28.0f,
        int fontIndex = 0
    );

    /// 自动加载跨平台系统 CJK 字体（Windows 微软雅黑/黑体、macOS PingFang、Linux Noto/WenQuanYi）
    bool LoadSystemCjkFont(const std::string& fontId, float bakedPixelHeight = 28.0f);

    /// 设置/获取未指定 fontId 时的默认 UI 字体（未设置时回退内置 8x8 ASCII 点阵字体）
    void SetDefaultFont(const std::string& fontId);
    const std::string& GetDefaultFont() const noexcept { return m_defaultFontId; }

    /// 将动态更新后的 TTF 字形图集同步到 AssetManager 与 SceneRenderer GPU 纹理缓存
    void SyncDynamicFonts(AssetManager& assets, SceneRenderer* renderer = nullptr);

    void PushClipRect(const Vec4& xywh);
    void PopClipRect();

    void DrawRect(const Vec2& pos, const Vec2& size, const Vec4& color);
    void DrawRectOutline(const Vec2& pos, const Vec2& size, float thickness, const Vec4& color);

    void DrawTexture(
        const std::string& textureKey,
        const Vec2& pos,
        const Vec2& size,
        const Vec2& uvMin = Vec2(0.0f, 0.0f),
        const Vec2& uvMax = Vec2(1.0f, 1.0f),
        const Vec4& tint = Vec4(1.0f),
        float rotationRad = 0.0f,
        bool nearest = false
    );

    /// Adobe 九宫格自适应缩放绘制（borderLTRB 为左右上下边距，单位为纹理像素归一化或像素比例）
    void DrawNineSlice(
        const std::string& textureKey,
        const Vec2& pos,
        const Vec2& size,
        const Vec4& borderUvLTRB,
        const Vec4& tint = Vec4(1.0f),
        bool nearest = false
    );

    void DrawProgressBar(
        const Vec2& pos,
        const Vec2& size,
        float fraction01,
        const Vec4& fgColor,
        const Vec4& bgColor,
        const Vec4& borderColor = Vec4(0.0f, 0.0f, 0.0f, 0.65f)
    );

    void DrawCrosshair(
        const Vec2& center,
        float gap,
        float lineLength,
        float thickness,
        const Vec4& color,
        bool centerDot = true
    );

    /// 环形扇区进度填充（用于原神体力条、技能冷却扫光与蓄力圆环）
    void DrawRadialFill(
        const Vec2& center,
        float innerRadius,
        float outerRadius,
        float fillFraction01,
        float startAngleRad,
        const Vec4& color,
        int segments = 32
    );

    /// 圆形轮廓线（用于雷达/小地图边框与技能外环）
    void DrawCircleOutline(
        const Vec2& center,
        float radius,
        float thickness,
        const Vec4& color,
        int segments = 32
    );

    /// 将 3D 世界坐标投影到屏幕像素坐标（返回是否在相机前方可见）
    static bool WorldToScreen(
        const Vec3& worldPos,
        const Mat4& viewProj,
        float screenWidth,
        float screenHeight,
        Vec2& outScreenPos
    ) noexcept;

    void DrawString(
        const std::string& utf8Text,
        const Vec2& pos,
        float fontSizePx,
        const Vec4& color,
        const std::string& fontId = {}
    );

    Vec2 MeasureString(const std::string& utf8Text, float fontSizePx, const std::string& fontId = {}) const;

    static bool HitTestRect(const Vec2& point, const Vec2& rectPos, const Vec2& rectSize) noexcept;

    /// 兼容批次访问接口（首次调用时按扁平顶点惰性切分）
    const std::vector<UiDrawBatch>& GetBatches() const;
    /// 零分配扁平顶点与绘制范围访问接口（供 SceneRenderer 主路径直接消费）
    const std::vector<UiVertex>& GetFlatVertices() const noexcept { return m_flatVertices; }
    const std::vector<UiDrawRange>& GetDrawRanges() const noexcept { return m_ranges; }
    float GetScreenWidth() const noexcept { return m_screenWidth; }
    float GetScreenHeight() const noexcept { return m_screenHeight; }

private:
    void InitBuiltinFont();
    void AppendQuad(
        const std::string& textureKey,
        bool nearest,
        bool alphaOnly,
        const Vec2& p0, const Vec2& p1, const Vec2& p2, const Vec2& p3,
        const Vec2& uv0, const Vec2& uv1, const Vec2& uv2, const Vec2& uv3,
        const Vec4& color
    );
    void AppendTriangle(
        const std::string& textureKey,
        bool nearest,
        bool alphaOnly,
        const Vec2& p0, const Vec2& p1, const Vec2& p2,
        const Vec2& uv0, const Vec2& uv1, const Vec2& uv2,
        const Vec4& color
    );

    float m_screenWidth = 1280.0f;
    float m_screenHeight = 720.0f;
    std::vector<Vec4> m_clipStack;
    std::vector<UiVertex> m_flatVertices;
    std::vector<UiDrawRange> m_ranges;
    mutable std::vector<UiDrawBatch> m_batches;
    mutable bool m_batchesDirty = true;
    mutable std::unordered_map<std::string, Vec2> m_measureCache;
    std::unordered_map<std::string, BitmapFont> m_fonts;
    std::unordered_map<std::string, std::shared_ptr<DynamicTtfFont>> m_ttfFonts;
    std::string m_defaultFontId;
    bool m_builtinTextureUploaded = false;
};

} // namespace vipterra
