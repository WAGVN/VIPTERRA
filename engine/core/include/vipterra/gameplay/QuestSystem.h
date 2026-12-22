#pragma once
/**
 * @file QuestSystem.h
 * @brief 通用分支对话图（DialogueGraph）与多目标任务/进度树（QuestSystem）
 */

#include <nlohmann/json.hpp>
#include <string>
#include <unordered_map>
#include <vector>

namespace vipterra {

struct DialogueChoice {
    std::string text;
    std::string nextNodeId;
    std::string conditionFlag;
    std::string grantFlag;
    std::string triggerEvent;
};

struct DialogueNode {
    std::string id;
    std::string speaker;
    std::string text;
    std::vector<DialogueChoice> choices;
};

class DialogueGraph {
public:
    bool LoadFromJson(const nlohmann::json& j);
    bool LoadFromFile(const std::string& path);

    const DialogueNode* Start(const std::string& startNodeId = "start") const;
    const DialogueNode* Choose(const std::string& currentNodeId, std::size_t choiceIndex,
                               std::unordered_map<std::string, bool>& worldFlags,
                               std::string* outTriggeredEvent = nullptr) const;

    const DialogueNode* GetNode(const std::string& nodeId) const;
    void Clear() { m_nodes.clear(); }

private:
    std::unordered_map<std::string, DialogueNode> m_nodes;
};

struct QuestObjective {
    std::string id;
    std::string description;
    int currentCount = 0;
    int requiredCount = 1;
    bool completed = false;
};

enum class QuestState : std::uint8_t {
    Locked    = 0,
    Available = 1,
    Active    = 2,
    Completed = 3
};

struct QuestDef {
    std::string id;
    std::string title;
    std::string description;
    std::vector<std::string> prerequisiteQuests;
    std::vector<QuestObjective> objectives;
    QuestState state = QuestState::Available;
};

class QuestSystem {
public:
    void RegisterQuest(QuestDef quest);
    bool StartQuest(const std::string& questId);
    bool UpdateObjective(const std::string& questId, const std::string& objectiveId, int addCount = 1);
    QuestState GetQuestState(const std::string& questId) const;
    const QuestDef* GetQuest(const std::string& questId) const;

    nlohmann::json SerializeProgress() const;
    void DeserializeProgress(const nlohmann::json& j);
    void Clear();

private:
    std::unordered_map<std::string, QuestDef> m_quests;
};

} // namespace vipterra
