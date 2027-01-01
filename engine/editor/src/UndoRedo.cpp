/**
 * @file UndoRedo.cpp
 * @brief 命令模式撤销 / 重做历史栈实现
 */

#include "vipterra/editor/UndoRedo.h"

namespace vipterra::editor {

void UndoRedoStack::Push(UndoCommand cmd, bool executeRedo) {
    if (executeRedo && cmd.redo) {
        cmd.redo();
    }
    m_undoStack.push_back(std::move(cmd));
    if (m_undoStack.size() > kMaxDepth) {
        m_undoStack.erase(m_undoStack.begin());
    }
    m_redoStack.clear();
}

bool UndoRedoStack::Undo() {
    if (m_undoStack.empty()) return false;
    UndoCommand cmd = std::move(m_undoStack.back());
    m_undoStack.pop_back();
    try {
        if (cmd.undo) cmd.undo();
    } catch (...) {
        m_undoStack.push_back(std::move(cmd));
        throw;
    }
    m_redoStack.push_back(std::move(cmd));
    return true;
}

bool UndoRedoStack::Redo() {
    if (m_redoStack.empty()) return false;
    UndoCommand cmd = std::move(m_redoStack.back());
    m_redoStack.pop_back();
    try {
        if (cmd.redo) cmd.redo();
    } catch (...) {
        m_redoStack.push_back(std::move(cmd));
        throw;
    }
    m_undoStack.push_back(std::move(cmd));
    return true;
}

void UndoRedoStack::Clear() {
    m_undoStack.clear();
    m_redoStack.clear();
}

} // namespace vipterra::editor
