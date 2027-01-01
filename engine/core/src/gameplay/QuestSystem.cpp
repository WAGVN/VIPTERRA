/**
 * @file QuestSystem.cpp
 * @brief 通用分支对话图与多目标任务/进度树实现
 */

#include "vipterra/gameplay/QuestSystem.h"
#include "vipterra/core/FileSystem.h"

#include <algorithm>

namespace vipterra {

bool DialogueGraph::LoadFromJson(const nlohmann::json& j) {
    if (!j.is_object() || !j.contains("nodes") || !j["nodes"].is_object()) return false;
    m_nodes.clear();
    try {
        for (const auto& [nodeId, val] : j["nodes"].items()) {
            if (!val.is_object()) continue;
            DialogueNode n;
            n.id = nodeId;
            if (val.contains("speaker") && val["speaker"].is_string()) n.speaker = val["speaker"].get<std::string>();
            if (val.contains("text") && val["text"].is_string()) n.text = val["text"].get<std::string>();
            if (val.contains("choices") && val["choices"].is_array()) {
                for (const auto& c : val["choices"]) {
                    if (!c.is_object()) continue;
                    DialogueChoice ch;
                    if (c.contains("text") && c["text"].is_string()) ch.text = c["text"].get<std::string>();
                    if (c.contains("next") && c["next"].is_string()) ch.nextNodeId = c["next"].get<std::string>();
                    if (c.contains("conditionFlag") && c["conditionFlag"].is_string()) ch.conditionFlag = c["conditionFlag"].get<std::string>();
                    if (c.contains("grantFlag") && c["grantFlag"].is_string()) ch.grantFlag = c["grantFlag"].get<std::string>();
                    if (c.contains("event") && c["event"].is_string()) ch.triggerEvent = c["event"].get<std::string>();
                    n.choices.push_back(std::move(ch));
                }
            }
            m_nodes[nodeId] = std::move(n);
        }
    } catch (...) {
        m_nodes.clear();
        return false;
    }
    return !m_nodes.empty();
}

bool DialogueGraph::LoadFromFile(const std::string& path) {
    std::string text;
    if (!FileSystem::ReadTextFile(FileSystem::ResolveAssetPath(path), text)) return false;
    try {
        return LoadFromJson(nlohmann::json::parse(text));
    } catch (...) {
        return false;
    }
}

const DialogueNode* DialogueGraph::GetNode(const std::string& nodeId) const {
    auto it = m_nodes.find(nodeId);
    return (it != m_nodes.end()) ? &it->second : nullptr;
}

const DialogueNode* DialogueGraph::Start(const std::string& startNodeId) const {
    return GetNode(startNodeId);
}

const DialogueNode* DialogueGraph::Choose(
    const std::string& currentNodeId,
    std::size_t choiceIndex,
    std::unordered_map<std::string, bool>& worldFlags,
    std::string* outTriggeredEvent
) const {
    if (outTriggeredEvent) outTriggeredEvent->clear();
    const DialogueNode* cur = GetNode(currentNodeId);
    if (!cur || choiceIndex >= cur->choices.size()) return nullptr;
    const DialogueChoice& ch = cur->choices[choiceIndex];
    if (!ch.conditionFlag.empty()) {
        auto fIt = worldFlags.find(ch.conditionFlag);
        if (fIt == worldFlags.end() || !fIt->second) {
            return cur;
        }
    }
    if (!ch.grantFlag.empty()) worldFlags[ch.grantFlag] = true;
    if (outTriggeredEvent) *outTriggeredEvent = ch.triggerEvent;
    return ch.nextNodeId.empty() ? nullptr : GetNode(ch.nextNodeId);
}

void QuestSystem::RegisterQuest(QuestDef quest) {
    if (quest.id.empty()) return;
    if (!quest.prerequisiteQuests.empty() && quest.state == QuestState::Available) {
        bool prereqOk = true;
        for (const auto& pre : quest.prerequisiteQuests) {
            if (GetQuestState(pre) != QuestState::Completed) {
                prereqOk = false;
                break;
            }
        }
        quest.state = prereqOk ? QuestState::Available : QuestState::Locked;
    }
    m_quests[quest.id] = std::move(quest);
}

bool QuestSystem::StartQuest(const std::string& questId) {
    auto it = m_quests.find(questId);
    if (it == m_quests.end()) return false;
    if (it->second.state != QuestState::Available) return false;
    for (const auto& pre : it->second.prerequisiteQuests) {
        if (GetQuestState(pre) != QuestState::Completed) return false;
    }
    it->second.state = QuestState::Active;
    return true;
}

bool QuestSystem::UpdateObjective(const std::string& questId, const std::string& objectiveId, int addCount) {
    auto it = m_quests.find(questId);
    if (it == m_quests.end()) return false;
    if (it->second.state == QuestState::Available) it->second.state = QuestState::Active;
    if (it->second.state != QuestState::Active) return false;

    bool updated = false;
    bool allDone = true;
    for (auto& obj : it->second.objectives) {
        const int req = std::max(0, obj.requiredCount);
        if (obj.id == objectiveId) {
            const std::int64_t sum = static_cast<std::int64_t>(obj.currentCount) + static_cast<std::int64_t>(addCount);
            obj.currentCount = static_cast<int>(std::clamp<std::int64_t>(sum, 0, req));
            obj.completed = (obj.currentCount >= req);
            updated = true;
        }
        if (!obj.completed) allDone = false;
    }
    if (updated && allDone && !it->second.objectives.empty()) {
        it->second.state = QuestState::Completed;
        // 解锁依赖本任务的后续任务
        for (auto& qkv : m_quests) {
            if (qkv.second.state != QuestState::Locked) continue;
            bool prereqOk = true;
            for (const auto& pre : qkv.second.prerequisiteQuests) {
                if (GetQuestState(pre) != QuestState::Completed) { prereqOk = false; break; }
            }
            if (prereqOk) qkv.second.state = QuestState::Available;
        }
    }
    return updated;
}

QuestState QuestSystem::GetQuestState(const std::string& questId) const {
    auto it = m_quests.find(questId);
    return (it != m_quests.end()) ? it->second.state : QuestState::Locked;
}

const QuestDef* QuestSystem::GetQuest(const std::string& questId) const {
    auto it = m_quests.find(questId);
    return (it != m_quests.end()) ? &it->second : nullptr;
}

nlohmann::json QuestSystem::SerializeProgress() const {
    nlohmann::json root = nlohmann::json::object();
    for (const auto& [qid, q] : m_quests) {
        nlohmann::json objs = nlohmann::json::object();
        for (const auto& o : q.objectives) {
            objs[o.id] = o.currentCount;
        }
        root[qid] = { {"state", static_cast<int>(q.state)}, {"objectives", std::move(objs)} };
    }
    return root;
}

void QuestSystem::DeserializeProgress(const nlohmann::json& j) {
    if (!j.is_object()) return;
    try {
        for (const auto& [qid, qVal] : j.items()) {
            if (!qVal.is_object()) continue;
            auto it = m_quests.find(qid);
            if (it == m_quests.end()) continue;
            if (qVal.contains("state") && qVal["state"].is_number_integer()) {
                const int rawState = qVal["state"].get<int>();
                it->second.state = static_cast<QuestState>(
                    std::clamp(rawState, 0, static_cast<int>(QuestState::Completed))
                );
            }
            if (qVal.contains("objectives") && qVal["objectives"].is_object()) {
                const auto& objs = qVal["objectives"];
                for (auto& o : it->second.objectives) {
                    if (objs.contains(o.id) && objs[o.id].is_number_integer()) {
                        const int req = std::max(0, o.requiredCount);
                        o.currentCount = std::clamp(objs[o.id].get<int>(), 0, req);
                        o.completed = (o.currentCount >= req);
                    }
                }
            }
        }
        // 反序列化后重新检查前置已完成的 Locked 任务并解锁
        for (auto& qkv : m_quests) {
            if (qkv.second.state != QuestState::Locked) continue;
            bool prereqOk = true;
            for (const auto& pre : qkv.second.prerequisiteQuests) {
                if (GetQuestState(pre) != QuestState::Completed) { prereqOk = false; break; }
            }
            if (prereqOk) qkv.second.state = QuestState::Available;
        }
    } catch (...) {
    }
}

void QuestSystem::Clear() {
    m_quests.clear();
}

} // namespace vipterra
