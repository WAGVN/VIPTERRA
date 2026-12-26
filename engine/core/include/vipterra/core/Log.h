#pragma once
/**
 * @file Log.h
 * @brief 线程安全分级日志系统
 * @details
 *  - 支持 Trace/Info/Warn/Error 级别、控制台输出与同步监听回调（供单元测试与插件捕获）；
 *  - 宏调用侧先通过无锁原子 ShouldLog() 过滤低级别日志，零代价跳过字符串拼接；
 *  - 历史环形缓冲区使用 std::deque + 单调 seq，支持编辑器控制台 O(Δ) 增量拉取。
 */

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

namespace vipterra {

enum class LogLevel : std::uint8_t {
    Trace = 0,
    Info  = 1,
    Warn  = 2,
    Error = 3
};

struct LogEntry {
    std::uint64_t seq = 0;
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
    bool ShouldLog(LogLevel level) const noexcept {
        return static_cast<int>(level) >= static_cast<int>(m_minLevel.load(std::memory_order_relaxed));
    }

    void SetConsoleEnabled(bool enabled);
    void Log(LogLevel level, const std::string& category, const std::string& message);

    /// 注册日志回调，返回句柄 ID 供后续移除（同步派发以兼容测试即时断言）
    std::uint64_t AddSink(LogSinkFn sink);
    void RemoveSink(std::uint64_t sinkId);

    /// 读取完整历史日志快照
    std::vector<LogEntry> GetHistory() const;

    /// 增量拷贝 seq > sinceSeq 的新日志，返回当前最新 seq
    std::uint64_t CopyHistoryDelta(std::uint64_t sinceSeq, std::vector<LogEntry>& outEntries) const;

    void ClearHistory();

    static const char* LevelToString(LogLevel level);

private:
    Logger() = default;

    mutable std::mutex m_mutex;
    std::atomic<LogLevel> m_minLevel{LogLevel::Info};
    bool m_consoleEnabled = true;
    std::uint64_t m_nextSinkId = 1;
    std::uint64_t m_nextSeq = 1;
    std::vector<std::pair<std::uint64_t, LogSinkFn>> m_sinks;
    std::deque<LogEntry> m_history;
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

#define VIPTERRA_LOG_AT(lvl, cat, ...) \
    do { \
        auto& vipterraLoggerRef_ = ::vipterra::Logger::Instance(); \
        if (vipterraLoggerRef_.ShouldLog(lvl)) { \
            vipterraLoggerRef_.Log((lvl), (cat), ::vipterra::detail::FormatConcat(__VA_ARGS__)); \
        } \
    } while (false)

#define VIPTERRA_LOG_TRACE(cat, ...) VIPTERRA_LOG_AT(::vipterra::LogLevel::Trace, (cat), __VA_ARGS__)
#define VIPTERRA_LOG_INFO(cat, ...)  VIPTERRA_LOG_AT(::vipterra::LogLevel::Info,  (cat), __VA_ARGS__)
#define VIPTERRA_LOG_WARN(cat, ...)  VIPTERRA_LOG_AT(::vipterra::LogLevel::Warn,  (cat), __VA_ARGS__)
#define VIPTERRA_LOG_ERROR(cat, ...) VIPTERRA_LOG_AT(::vipterra::LogLevel::Error, (cat), __VA_ARGS__)

} // namespace vipterra
