#pragma once
/**
 * @file Log.h
 * @brief 线程安全分级日志系统
 * @details 支持 Trace/Info/Warn/Error 级别、控制台着色输出以及自定义监听回调（供编辑器日志面板与测试捕获）
 */

#include <functional>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>
#include <cstdint>

namespace vipterra {

enum class LogLevel : std::uint8_t {
    Trace = 0,
    Info  = 1,
    Warn  = 2,
    Error = 3
};

struct LogEntry {
    LogLevel level = LogLevel::Info;
    std::string category;
    std::string message;
    std::string timestamp;
};

using LogSinkFn = std::function<void(const LogEntry&)>;

class Logger {
public:
    static Logger& Instance();

    void SetMinLevel(LogLevel level);
    LogLevel GetMinLevel() const;

    void SetConsoleEnabled(bool enabled);
    void Log(LogLevel level, const std::string& category, const std::string& message);

    /// 注册日志回调，返回句柄 ID 供后续移除
    std::uint64_t AddSink(LogSinkFn sink);
    void RemoveSink(std::uint64_t sinkId);

    /// 读取历史日志快照（供编辑器控制台显示）
    std::vector<LogEntry> GetHistory() const;
    void ClearHistory();

    static const char* LevelToString(LogLevel level);

private:
    Logger() = default;

    mutable std::mutex m_mutex;
    LogLevel m_minLevel = LogLevel::Info;
    bool m_consoleEnabled = true;
    std::uint64_t m_nextSinkId = 1;
    std::vector<std::pair<std::uint64_t, LogSinkFn>> m_sinks;
    std::vector<LogEntry> m_history;
    static constexpr std::size_t kMaxHistoryCount = 2000;
};

// 内部流式拼装辅助函数
namespace detail {
    template <typename... Args>
    inline std::string FormatConcat(Args&&... args) {
        std::ostringstream oss;
        (oss << ... << std::forward<Args>(args));
        return oss.str();
    }
}

#define VIPTERRA_LOG_TRACE(cat, ...) ::vipterra::Logger::Instance().Log(::vipterra::LogLevel::Trace, (cat), ::vipterra::detail::FormatConcat(__VA_ARGS__))
#define VIPTERRA_LOG_INFO(cat, ...)  ::vipterra::Logger::Instance().Log(::vipterra::LogLevel::Info,  (cat), ::vipterra::detail::FormatConcat(__VA_ARGS__))
#define VIPTERRA_LOG_WARN(cat, ...)  ::vipterra::Logger::Instance().Log(::vipterra::LogLevel::Warn,  (cat), ::vipterra::detail::FormatConcat(__VA_ARGS__))
#define VIPTERRA_LOG_ERROR(cat, ...) ::vipterra::Logger::Instance().Log(::vipterra::LogLevel::Error, (cat), ::vipterra::detail::FormatConcat(__VA_ARGS__))

} // namespace vipterra
