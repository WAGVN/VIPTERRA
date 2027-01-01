/**
 * @file Log.cpp
 * @brief 线程安全分级日志系统实现
 */

#include "vipterra/core/Log.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <iostream>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace vipterra {

namespace {
#if defined(_WIN32)
/// 确保 Windows 控制台输出使用 UTF-8 代码页，避免中文日志在默认 GBK 终端下乱码
void EnsureWindowsUtf8Console() {
    static const bool s_initialized = []() {
        SetConsoleOutputCP(CP_UTF8);
        return true;
    }();
    (void)s_initialized;
}
#endif

std::string MakeTimestamp() {
    using namespace std::chrono;
    const auto now = system_clock::now();
    const auto tt  = system_clock::to_time_t(now);
    const auto ms  = static_cast<int>((duration_cast<milliseconds>(now.time_since_epoch()) % 1000).count());

    std::tm tmBuf{};
#if defined(_WIN32)
    localtime_s(&tmBuf, &tt);
#else
    localtime_r(&tt, &tmBuf);
#endif

    char buf[16];
    const int n = std::snprintf(
        buf, sizeof(buf),
        "%02d:%02d:%02d.%03d",
        tmBuf.tm_hour, tmBuf.tm_min, tmBuf.tm_sec, ms
    );
    return (n > 0) ? std::string(buf, static_cast<std::size_t>(std::min<int>(n, static_cast<int>(sizeof(buf) - 1)))) : std::string();
}
} // namespace

Logger& Logger::Instance() {
#if defined(_WIN32)
    EnsureWindowsUtf8Console();
#endif
    static Logger s_instance;
    return s_instance;
}

void Logger::SetMinLevel(LogLevel level) {
    m_minLevel.store(level, std::memory_order_relaxed);
}

LogLevel Logger::GetMinLevel() const {
    return m_minLevel.load(std::memory_order_relaxed);
}

void Logger::SetConsoleEnabled(bool enabled) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_consoleEnabled = enabled;
}

const char* Logger::LevelToString(LogLevel level) {
    switch (level) {
        case LogLevel::Trace: return "TRACE";
        case LogLevel::Info:  return "INFO";
        case LogLevel::Warn:  return "WARN";
        case LogLevel::Error: return "ERROR";
    }
    return "INFO";
}

void Logger::Log(LogLevel level, const std::string& category, const std::string& message) {
    if (!ShouldLog(level)) {
        return;
    }

    LogEntry entry;
    std::vector<LogSinkFn> sinkSnapshot;
    bool printConsole = false;
    const std::string timestamp = MakeTimestamp();

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!ShouldLog(level)) {
            return;
        }
        entry.seq = m_nextSeq++;
        entry.level = level;
        entry.category = category;
        entry.message = message;
        entry.timestamp = timestamp;

        if (m_history.size() >= kMaxHistoryCount) {
            m_history.pop_front();
        }
        m_history.push_back(entry);

        printConsole = m_consoleEnabled;
        if (!m_sinks.empty()) {
            sinkSnapshot.reserve(m_sinks.size());
            for (const auto& pair : m_sinks) {
                sinkSnapshot.push_back(pair.second);
            }
        }
    }

    if (printConsole) {
        static std::mutex s_consoleMutex;
        std::string line;
        line.reserve(timestamp.size() + category.size() + message.size() + 24);
        line.push_back('[');
        line.append(timestamp);
        line.append("] [");
        line.append(LevelToString(level));
        line.append("] [");
        line.append(category);
        line.append("] ");
        line.append(message);
        line.push_back('\n');
        std::lock_guard<std::mutex> cLock(s_consoleMutex);
        std::ostream& os = (level == LogLevel::Error) ? std::cerr : std::cout;
        os.write(line.data(), static_cast<std::streamsize>(line.size()));
    }

    for (const auto& sink : sinkSnapshot) {
        if (sink) sink(entry);
    }
}

std::uint64_t Logger::AddSink(LogSinkFn sink) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const std::uint64_t id = m_nextSinkId++;
    m_sinks.emplace_back(id, std::move(sink));
    return id;
}

void Logger::RemoveSink(std::uint64_t sinkId) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_sinks.erase(
        std::remove_if(m_sinks.begin(), m_sinks.end(), [sinkId](const auto& p) { return p.first == sinkId; }),
        m_sinks.end()
    );
}

std::vector<LogEntry> Logger::GetHistory() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return std::vector<LogEntry>(m_history.begin(), m_history.end());
}

std::uint64_t Logger::CopyHistoryDelta(std::uint64_t sinceSeq, std::vector<LogEntry>& outEntries) const {
    outEntries.clear();
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_history.empty()) {
        return sinceSeq;
    }
    for (const auto& e : m_history) {
        if (e.seq > sinceSeq) {
            outEntries.push_back(e);
        }
    }
    return m_history.back().seq;
}

void Logger::ClearHistory() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_history.clear();
}

} // namespace vipterra
