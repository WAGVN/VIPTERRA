/**
 * @file LocalizationSystem.cpp
 * @brief 多语言本地化系统实现（JSON 语言包扫描、合并覆盖、四级回退、单遍模板插值与资产路由）
 */

#include "vipterra/localization/LocalizationSystem.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <system_error>

namespace vipterra {

bool LocalizationSystem::LoadLanguageFile(const std::string& jsonPath) {
    const std::string resolved = FileSystem::ResolveAssetPath(jsonPath);
    std::string text;
    if (!FileSystem::ReadTextFile(resolved, text)) {
        VIPTERRA_LOG_WARN("Localization", "Failed to read locale file: ", jsonPath);
        return false;
    }

    try {
        const nlohmann::json j = nlohmann::json::parse(text);
        if (!j.is_object()) return false;

        const fs::path fp = fs::u8path(resolved);
        const std::string stem = fp.stem().u8string();

        LanguageInfo info;
        if (j.contains("meta") && j["meta"].is_object()) {
            const auto& meta = j["meta"];
            info.code = meta.value("code", stem);
            info.displayName = meta.value("displayName", info.code);
            info.fontId = meta.value("fontId", "");
            info.fallback = meta.value("fallback", "");
        } else {
            info.code = stem;
            info.displayName = stem;
        }
        if (info.code.empty()) return false;

        auto& table = m_tables[info.code];
        if (table.info.code.empty()) {
            table.info = info;
        } else {
            // 后续覆盖包保留原有元数据，仅在显式提供非空字段时更新
            if (!info.displayName.empty() && info.displayName != info.code) table.info.displayName = info.displayName;
            if (!info.fontId.empty()) table.info.fontId = info.fontId;
            if (!info.fallback.empty()) table.info.fallback = info.fallback;
        }

        const auto* stringsObj = (j.contains("strings") && j["strings"].is_object())
            ? &j["strings"]
            : (!j.contains("meta") ? &j : nullptr);
        if (stringsObj) {
            for (const auto& [k, v] : stringsObj->items()) {
                if (v.is_string()) {
                    table.strings[k] = v.get<std::string>();
                }
            }
        }
        return true;
    } catch (const std::exception& ex) {
        VIPTERRA_LOG_ERROR("Localization", "Failed to parse locale JSON (", jsonPath, "): ", ex.what());
        return false;
    }
}

int LocalizationSystem::LoadDirectory(const std::string& dirPath) {
    const std::string resolvedDir = FileSystem::ResolveAssetPath(dirPath);
    const fs::path dp = fs::u8path(resolvedDir);
    std::error_code ec;
    if (!fs::exists(dp, ec) || !fs::is_directory(dp, ec)) {
        VIPTERRA_LOG_WARN("Localization", "Locale directory not found: ", dirPath);
        return 0;
    }

    std::vector<fs::path> files;
    for (const auto& entry : fs::directory_iterator(dp, ec)) {
        if (entry.is_regular_file(ec) && entry.path().extension() == ".json") {
            files.push_back(entry.path());
        }
    }
    std::sort(files.begin(), files.end());

    int loaded = 0;
    for (const auto& f : files) {
        if (LoadLanguageFile(f.u8string())) {
            ++loaded;
        }
    }
    return loaded;
}

void LocalizationSystem::RegisterLanguage(const LanguageInfo& info) {
    if (info.code.empty()) return;
    auto& table = m_tables[info.code];
    table.info = info;
    if (table.info.displayName.empty()) {
        table.info.displayName = info.code;
    }
}

void LocalizationSystem::SetString(const std::string& langCode, const std::string& key, const std::string& value) {
    if (langCode.empty() || key.empty()) return;
    auto& table = m_tables[langCode];
    if (table.info.code.empty()) {
        table.info.code = langCode;
        table.info.displayName = langCode;
    }
    table.strings[key] = value;
}

bool LocalizationSystem::SetLanguage(const std::string& langCode, EventBus* eventBus) {
    if (langCode.empty() || m_tables.find(langCode) == m_tables.end()) {
        return false;
    }
    const std::string prev = m_activeLanguage;
    m_activeLanguage = langCode;
    if (eventBus && prev != m_activeLanguage) {
        eventBus->Publish(LocaleChangedEvent{m_activeLanguage, prev});
    }
    return true;
}

void LocalizationSystem::SetDefaultLanguage(const std::string& langCode) {
    if (!langCode.empty()) {
        m_defaultLanguage = langCode;
    }
}

std::vector<LanguageInfo> LocalizationSystem::GetAvailableLanguages() const {
    std::vector<LanguageInfo> list;
    list.reserve(m_tables.size());
    for (const auto& kv : m_tables) {
        list.push_back(kv.second.info);
    }
    std::sort(list.begin(), list.end(), [](const LanguageInfo& a, const LanguageInfo& b) {
        return a.code < b.code;
    });
    return list;
}

const LanguageInfo* LocalizationSystem::GetLanguageInfo(const std::string& langCode) const {
    auto it = m_tables.find(langCode);
    return (it != m_tables.end()) ? &it->second.info : nullptr;
}

const std::string* LocalizationSystem::FindString(const std::string& langCode, const std::string& key) const {
    auto it = m_tables.find(langCode);
    if (it == m_tables.end()) return nullptr;
    auto sIt = it->second.strings.find(key);
    return (sIt != it->second.strings.end()) ? &sIt->second : nullptr;
}

std::string LocalizationSystem::Translate(const std::string& key) const {
    if (const std::string* s = FindString(m_activeLanguage, key)) {
        return *s;
    }
    std::vector<std::string> visited{m_activeLanguage};
    std::string cur = m_activeLanguage;
    for (int hop = 0; hop < 16; ++hop) {
        const LanguageInfo* info = GetLanguageInfo(cur);
        if (!info || info->fallback.empty()) break;
        const std::string& fbCode = info->fallback;
        if (std::find(visited.begin(), visited.end(), fbCode) != visited.end()) break;
        visited.push_back(fbCode);
        if (const std::string* fb = FindString(fbCode, key)) {
            return *fb;
        }
        cur = fbCode;
    }
    if (std::find(visited.begin(), visited.end(), m_defaultLanguage) == visited.end()) {
        if (const std::string* def = FindString(m_defaultLanguage, key)) {
            return *def;
        }
    }
    return key;
}

std::string LocalizationSystem::Format(const std::string& key, const std::unordered_map<std::string, std::string>& args) const {
    const std::string tmpl = Translate(key);
    if (args.empty() || tmpl.find('{') == std::string::npos) {
        return tmpl;
    }

    std::string out;
    out.reserve(tmpl.size() + 32);
    std::size_t i = 0;
    while (i < tmpl.size()) {
        if (tmpl[i] == '{') {
            const std::size_t close = tmpl.find('}', i + 1);
            if (close != std::string::npos) {
                const std::string token = tmpl.substr(i + 1, close - i - 1);
                if (auto it = args.find(token); it != args.end()) {
                    out.append(it->second);
                    i = close + 1;
                    continue;
                }
            }
        }
        out.push_back(tmpl[i]);
        ++i;
    }
    return out;
}

std::string LocalizationSystem::ResolveLocalizedAsset(const std::string& assetPath) const {
    if (assetPath.empty()) return {};

    // 保留 project:// 或 engine:// 前缀，将路径拆分为目录前缀与文件名，尝试插入语言子目录
    std::string prefix;
    std::string rest = assetPath;
    if (rest.rfind("project://", 0) == 0) {
        prefix = "project://";
        rest = rest.substr(10);
    } else if (rest.rfind("engine://", 0) == 0) {
        prefix = "engine://";
        rest = rest.substr(9);
    }

    const fs::path p = fs::u8path(FileSystem::NormalizePath(rest));
    const std::string parent = p.has_parent_path() ? p.parent_path().generic_u8string() : std::string{};
    const std::string file = p.filename().u8string();

    auto tryLang = [&](const std::string& lang) -> std::string {
        if (lang.empty()) return {};
        const std::string rel = parent.empty() ? (lang + "/" + file) : (parent + "/" + lang + "/" + file);
        const std::string candidate = prefix + rel;
        const std::string resolved = FileSystem::ResolveAssetPath(candidate);
        if (FileSystem::Exists(resolved)) {
            return candidate;
        }
        return {};
    };

    if (const std::string hit = tryLang(m_activeLanguage); !hit.empty()) return hit;
    std::vector<std::string> visited{m_activeLanguage};
    std::string cur = m_activeLanguage;
    for (int hop = 0; hop < 16; ++hop) {
        const LanguageInfo* info = GetLanguageInfo(cur);
        if (!info || info->fallback.empty()) break;
        const std::string& fbCode = info->fallback;
        if (std::find(visited.begin(), visited.end(), fbCode) != visited.end()) break;
        visited.push_back(fbCode);
        if (const std::string fbHit = tryLang(fbCode); !fbHit.empty()) return fbHit;
        cur = fbCode;
    }
    if (std::find(visited.begin(), visited.end(), m_defaultLanguage) == visited.end()) {
        if (const std::string defHit = tryLang(m_defaultLanguage); !defHit.empty()) return defHit;
    }
    return assetPath;
}

bool LocalizationSystem::SavePreference(const std::string& filePath) const {
    const std::string resolved = FileSystem::ResolveWritePath(filePath);
    nlohmann::json j;
    j["language"] = m_activeLanguage;
    return FileSystem::WriteTextFile(resolved, j.dump(2));
}

bool LocalizationSystem::LoadPreference(const std::string& filePath, EventBus* eventBus) {
    const std::string resolved = FileSystem::ResolveAssetPath(filePath);
    std::string text;
    if (!FileSystem::ReadTextFile(resolved, text)) return false;
    try {
        const nlohmann::json j = nlohmann::json::parse(text);
        const std::string lang = j.value("language", "");
        if (lang.empty()) return false;
        return SetLanguage(lang, eventBus);
    } catch (...) {
        return false;
    }
}

void LocalizationSystem::Clear() {
    m_tables.clear();
    m_activeLanguage = "en-US";
    m_defaultLanguage = "en-US";
}

} // namespace vipterra
