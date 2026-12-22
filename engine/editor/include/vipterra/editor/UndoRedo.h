#pragma once
/**
 * @file UndoRedo.h
 * @brief 命令模式撤销 / 重做历史栈
 */

#include <functional>
#include <string>
#include <vector>

namespace vipterra::editor {

struct UndoCommand {
    std::string label;
    std::function<void()> undo;
    std::function<void()> redo;
};

class UndoRedoStack {
public:
    void Push(UndoCommand cmd, bool executeRedo = false);
    bool Undo();
    bool Redo();
    void Clear();

    bool CanUndo() const noexcept { return !m_undoStack.empty(); }
    bool CanRedo() const noexcept { return !m_redoStack.empty(); }
    std::size_t UndoCount() const noexcept { return m_undoStack.size(); }
    std::size_t RedoCount() const noexcept { return m_redoStack.size(); }
    std::string PeekUndoLabel() const { return m_undoStack.empty() ? "" : m_undoStack.back().label; }

private:
    std::vector<UndoCommand> m_undoStack;
    std::vector<UndoCommand> m_redoStack;
    static constexpr std::size_t kMaxDepth = 128;
};

} // namespace vipterra::editor
