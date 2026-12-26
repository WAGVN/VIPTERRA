#pragma once
/**
 * @file LocalizationSystem.h
 * @brief 游戏多语言本地化系统（支持目录自动扫描、层级回退、模板插值、资产本地化与偏好持久化）
 * @details
 *  设计目标：
 *   - 开发者只需向项目 `assets/locales/*.json` 添加语言包即可被自动发现并出现在设置菜单语言栏；
 *   - 支持同一语言多次加载覆盖（Mod / DLC 语言包覆盖）；
 *   - 查词遵循「当前语言 -> 语言指定 fallback -> 默认语言 -> 原 Key」四级安全回退；
 *   - 切换语言时通过 EventBus 发布 `LocaleChangedEvent` 通知订阅者。
 */

#include "vipterra/core/EventBus.h"

#include <string>
#include <unordered_map>
#include <vector>

namespace vipterra {

/// 语言包元信息描述（用于设置界面语言栏显示与关联字体切换）
struct LanguageInfo {
    std::string code;        ///< 标准语言代码（如 "zh-CN", "en-US", "ja-JP"）
    std::string displayName; ///< 显示名称（如 "简体中文", "English", "日本語"）
    std::string fontId;      ///< 首选 UiCanvas 字体 ID（为空时回退默认字体）
    std::string fallback;    ///< 缺失词条优先回退语言代码
};

/// 语言切换事件（通过 EventBus::Publish 广播）
struct LocaleChangedEvent {
    std::string language;
    std::string previous;
};

class LocalizationSystem {
public:
    LocalizationSystem() = default;

    /// 加载单个 JSON 语言包文件（同 code 多次加载将增量覆盖词条）
    bool LoadLanguageFile(const std::string& jsonPath);

    /// 扫描目录下全部 .json 语言包并按文件名排序加载，返回成功加载数量
    int LoadDirectory(const std::string& dirPath);

    /// 注册或更新语言元数据
    void RegisterLanguage(const LanguageInfo& info);

    /// 动态写入或覆盖单条本地化译文
    void SetString(const std::string& langCode, const std::string& key, const std::string& value);

    /// 切换当前激活语言（成功且未禁用事件时发布 LocaleChangedEvent）
    bool SetLanguage(const std::string& langCode, EventBus* eventBus = nullptr);
    const std::string& GetLanguage() const noexcept { return m_activeLanguage; }

    /// 设置/获取全局兜底默认语言
    void SetDefaultLanguage(const std::string& langCode);
    const std::string& GetDefaultLanguage() const noexcept { return m_defaultLanguage; }

    /// 按 code 排序返回全部可用语言列表，供游戏“设置 -> 语言”栏直接渲染
    std::vector<LanguageInfo> GetAvailableLanguages() const;
    const LanguageInfo* GetLanguageInfo(const std::string& langCode) const;

    /// 翻译指定 Key（按 当前语言 -> fallback -> 默认语言 -> 原 key 逐级回退）
    std::string Translate(const std::string& key) const;

    /// 翻译并单遍替换 `{param}` 占位符（避免替换值内的花括号被二次递归展开）
    std::string Format(const std::string& key, const std::unordered_map<std::string, std::string>& args) const;

    /// 按当前语言解析本地化资产路径（依次检查 `<dir>/<lang>/<file>` -> `<dir>/<fallback>/<file>` -> 原路径）
    std::string ResolveLocalizedAsset(const std::string& assetPath) const;

    /// 保存/读取玩家语言偏好 JSON（`{"language": "..."}`）
    bool SavePreference(const std::string& filePath) const;
    bool LoadPreference(const std::string& filePath, EventBus* eventBus = nullptr);

    /// 清空全部已加载语言数据并复位默认激活语言
    void Clear();

private:
    struct LanguageTable {
        LanguageInfo info;
        std::unordered_map<std::string, std::string> strings;
    };

    const std::string* FindString(const std::string& langCode, const std::string& key) const;

    std::unordered_map<std::string, LanguageTable> m_tables;
    std::string m_activeLanguage = "en-US";
    std::string m_defaultLanguage = "en-US";
};

} // namespace vipterra
