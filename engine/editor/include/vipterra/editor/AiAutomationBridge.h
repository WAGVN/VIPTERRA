#pragma once
/**
 * @file AiAutomationBridge.h
 * @brief AI 原生多通道自动化控制桥接器（Batch / Stdio / Local HTTP JSON-RPC 2.0）
 */

#include "vipterra/editor/EditorCommandRegistry.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

namespace vipterra::editor {

class AiAutomationBridge {
public:
    AiAutomationBridge() = default;
    ~AiAutomationBridge();

    /// 模式 1：批量执行 JSON 文件中的 JSON-RPC 指令序列并写入报告
    static bool RunBatchFile(EditorCommandRegistry& registry, const std::string& inputJsonPath, const std::string& outputReportPath = {});

    /// 模式 2：从标准输入逐行读取 JSON-RPC 2.0 并从标准输出回写（适合 AI 代理作为子进程驱动）
    static void RunStdioLoop(EditorCommandRegistry& registry);

    /// 模式 3：启动本地回环 HTTP POST /rpc 服务（同步完成 bind/listen，失败立即返回 false）
    bool StartHttpServer(int port);
    void StopHttpServer();

    /// 主线程每帧调用，排空来自 HTTP 线程的待处理 RPC 请求
    void PumpPendingRequests(EditorCommandRegistry& registry);

    bool IsHttpServerRunning() const noexcept { return m_running.load(); }
    int GetPort() const noexcept { return m_port; }

private:
    struct PendingRequest {
        std::string body;
        std::string response;
        bool done = false;
        bool cancelled = false;
    };

    std::atomic<bool> m_running{false};
    int m_port = 0;
    std::intptr_t m_serverSock = -1;
    bool m_wsaInitialized = false;
    std::thread m_serverThread;
    std::mutex m_queueMutex;
    std::condition_variable m_queueCv;
    std::vector<std::shared_ptr<PendingRequest>> m_queue;
};

} // namespace vipterra::editor
