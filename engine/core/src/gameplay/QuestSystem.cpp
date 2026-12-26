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
    for (const auto& [nodeId, val] : j["nodes"].items()) {
        DialogueNode n;
        n.id = nodeId;
        n.speaker = val.value("speaker", "");
        n.text = val.value("text", "");
        if (val.contains("choices") && val["choices"].is_array()) {
            for (const auto& c : val["choices"]) {
                DialogueChoice ch;
                ch.text = c.value("text", "");
                ch.nextNodeId = c.value("next", "");
                ch.conditionFlag = c.value("conditionFlag", "");
                ch.grantFlag = c.value("grantFlag", "");
                ch.triggerEvent = c.value("event", "");
                n.choices.push_back(std::move(ch));
            }
        }
        m_nodes[nodeId] = std::move(n);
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
    const DialogueNode* cur = GetNode(currentNodeId);
    if (!cur || choiceIndex >= cur->choices.size()) return nullptr;
    const DialogueChoice& ch = cur->choices[choiceIndex];
    if (!ch.conditionFlag.empty() && !worldFlags[ch.conditionFlag]) {
        return cur;
    }
    if (!ch.grantFlag.empty()) worldFlags[ch.grantFlag] = true;
    if (outTriggeredEvent) *outTriggeredEvent = ch.triggerEvent;
    return ch.nextNodeId.empty() ? nullptr : GetNode(ch.nextNodeId);
}

void QuestSystem::RegisterQuest(QuestDef quest) {
    if (quest.id.empty()) return;
    if (!quest.prerequisiteQuests.empty() && quest.state == QuestState::Available) {
        quest.state = QuestState::Locked;
    }
    m_quests[quest.id] = std::move(quest);
}

bool QuestSystem::StartQuest(const std::string& questId) {
    auto it = m_quests.find(questId);
    if (it == m_quests.end()) return false;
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
        if (obj.id == objectiveId) {
            obj.currentCount = std::clamp(obj.currentCount + addCount, 0, obj.requiredCount);
            obj.completed = (obj.currentCount >= obj.requiredCount);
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
    for (const auto& [qid, qVal] : j.items()) {
        auto it = m_quests.find(qid);
        if (it == m_quests.end()) continue;
        if (qVal.contains("state")) it->second.state = static_cast<QuestState>(qVal["state"].get<int>());
        if (qVal.contains("objectives") && qVal["objectives"].is_object()) {
            for (auto& o : it->second.objectives) {
                if (qVal["objectives"].contains(o.id)) {
                    o.currentCount = qVal["objectives"][o.id].get<int>();
                    o.completed = (o.currentCount >= o.requiredCount);
                }
            }
        }
    }
}

void QuestSystem::Clear() {
    m_quests.clear();
}

} // namespace vipterra
