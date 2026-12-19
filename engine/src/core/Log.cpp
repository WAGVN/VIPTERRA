/**
 * @file Log.cpp
 * @brief 线程安全分级日志系统实现
 */

#include "vipterra/core/Log.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <iostream>

namespace vipterra {

namespace {
std::string MakeTimestamp() {
    using namespace std::chrono;
    const auto now = system_clock::now();
    const auto tt  = system_clock::to_time_t(now);
    const auto ms  = duration_cast<milliseconds>(now.time_since_epoch()) % 1000;

    std::tm tmBuf{};
#if defined(_WIN32)
    localtime_s(&tmBuf, &tt);
#else
    localtime_r(&tt, &tmBuf);
#endif

    std::ostringstream oss;
    oss << std::put_time(&tmBuf, "%H:%M:%S")
        << '.' << std::setfill('0') << std::setw(3) << ms.count();
    return oss.str();
}
} // namespace

Logger& Logger::Instance() {
    static Logger s_instance;
    return s_instance;
}

void Logger::SetMinLevel(LogLevel level) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_minLevel = level;
}

LogLevel Logger::GetMinLevel() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_minLevel;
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
    LogEntry entry;
    std::vector<LogSinkFn> sinkSnapshot;
    bool printConsole = false;

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (static_cast<int>(level) < static_cast<int>(m_minLevel)) {
            return;
        }
        entry.level = level;
        entry.category = category;
        entry.message = message;
        entry.timestamp = MakeTimestamp();

        if (m_history.size() >= kMaxHistoryCount) {
            m_history.erase(m_history.begin());
        }
        m_history.push_back(entry);

        printConsole = m_consoleEnabled;
        sinkSnapshot.reserve(m_sinks.size());
        for (const auto& pair : m_sinks) {
            sinkSnapshot.push_back(pair.second);
        }
    }

    if (printConsole) {
        std::ostream& os = (level == LogLevel::Error) ? std::cerr : std::cout;
        os << "[" << entry.timestamp << "] [" << LevelToString(level) << "] [" << category << "] " << message << "\n";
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
    return m_history;
}

void Logger::ClearHistory() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_history.clear();
}

} // namespace vipterra
