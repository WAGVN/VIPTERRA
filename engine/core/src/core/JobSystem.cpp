/**
 * @file JobSystem.cpp
 * @brief 全局持久化工作线程池与调用线程协同 ParallelFor 实现
 */

#include "vipterra/core/JobSystem.h"

#include <algorithm>
#include <memory>

namespace vipterra {

JobSystem& JobSystem::Instance() {
    static JobSystem s_instance;
    return s_instance;
}

JobSystem::~JobSystem() {
    Shutdown();
}

void JobSystem::Initialize(std::uint32_t workerCount) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_initialized.load(std::memory_order_relaxed)) return;

    if (workerCount == 0) {
        const std::uint32_t hw = std::thread::hardware_concurrency();
        const std::uint32_t target = (hw > 1u) ? (hw - 1u) : 1u;
        workerCount = std::clamp(target, 1u, 12u);
    }

    m_stopping.store(false, std::memory_order_relaxed);
    m_workerCount.store(workerCount, std::memory_order_release);
    m_workers.reserve(workerCount);
    for (std::uint32_t i = 0; i < workerCount; ++i) {
        m_workers.emplace_back([this]() { WorkerLoop(); });
    }
    m_initialized.store(true, std::memory_order_release);
}

void JobSystem::EnsureStarted() {
    if (!m_initialized.load(std::memory_order_acquire)) {
        Initialize(0);
    }
}

void JobSystem::Shutdown() {
    std::vector<std::thread> workersToJoin;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_initialized.load(std::memory_order_relaxed)) return;
        m_stopping.store(true, std::memory_order_release);
        m_initialized.store(false, std::memory_order_release);
        m_workerCount.store(0, std::memory_order_release);
        while (!m_tasks.empty()) {
            m_tasks.pop();
        }
        workersToJoin.swap(m_workers);
    }
    m_cv.notify_all();
    for (auto& w : workersToJoin) {
        if (w.joinable()) {
            w.join();
        }
    }
}

void JobSystem::Enqueue(std::function<void()> task) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stopping.load(std::memory_order_relaxed)) return;
        m_tasks.push(std::move(task));
    }
    m_cv.notify_one();
}

void JobSystem::WorkerLoop() {
    for (;;) {
        std::function<void()> task;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_cv.wait(lock, [this]() {
                return m_stopping.load(std::memory_order_acquire) || !m_tasks.empty();
            });
            if (m_stopping.load(std::memory_order_acquire) && m_tasks.empty()) {
                return;
            }
            task = std::move(m_tasks.front());
            m_tasks.pop();
        }
        if (task) {
            task();
        }
    }
}

bool JobSystem::HelpExecuteOne() {
    std::function<void()> task;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_tasks.empty()) return false;
        task = std::move(m_tasks.front());
        m_tasks.pop();
    }
    if (task) {
        task();
    }
    return true;
}

void JobSystem::ParallelFor(
    std::size_t count,
    std::size_t grainSize,
    const std::function<void(std::size_t begin, std::size_t end)>& fn
) {
    if (count == 0 || !fn) return;
    const std::size_t effectiveGrain = std::max<std::size_t>(1, grainSize);
    if (count <= effectiveGrain) {
        fn(0, count);
        return;
    }

    EnsureStarted();
    const std::uint32_t workers = m_workerCount.load(std::memory_order_acquire);
    if (workers <= 1) {
        fn(0, count);
        return;
    }

    const std::size_t chunkCount = (count + effectiveGrain - 1) / effectiveGrain;
    if (chunkCount <= 1) {
        fn(0, count);
        return;
    }

    struct SharedState {
        std::atomic<std::size_t> nextChunk{0};
        std::atomic<std::size_t> doneChunks{0};
        std::mutex excMutex;
        std::exception_ptr firstException;
        std::mutex doneMutex;
        std::condition_variable doneCv;
    };

    auto state = std::make_shared<SharedState>();
    auto runChunks = [state, count, effectiveGrain, chunkCount, &fn]() {
        for (;;) {
            const std::size_t c = state->nextChunk.fetch_add(1, std::memory_order_relaxed);
            if (c >= chunkCount) break;

            const std::size_t begin = c * effectiveGrain;
            const std::size_t end = std::min(count, begin + effectiveGrain);
            try {
                fn(begin, end);
            } catch (...) {
                std::lock_guard<std::mutex> lock(state->excMutex);
                if (!state->firstException) {
                    state->firstException = std::current_exception();
                }
            }

            if (state->doneChunks.fetch_add(1, std::memory_order_acq_rel) + 1 == chunkCount) {
                std::lock_guard<std::mutex> lock(state->doneMutex);
                state->doneCv.notify_all();
            }
        }
    };

    // 唤醒最多 (chunkCount - 1) 或 workerCount 个工作线程协同动态领任务，调用线程本身也立即参与执行
    const std::size_t dispatches = std::min<std::size_t>(chunkCount - 1, workers);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_stopping.load(std::memory_order_relaxed)) {
            for (std::size_t i = 0; i < dispatches; ++i) {
                m_tasks.push(runChunks);
            }
        }
    }
    m_cv.notify_all();

    // 调用线程参与分块执行，减少尾延迟并避免死锁
    runChunks();

    // 若还有外部分块尚未结束，先帮着消化其他任务或短暂等待完成通知
    while (state->doneChunks.load(std::memory_order_acquire) < chunkCount) {
        if (!HelpExecuteOne()) {
            std::unique_lock<std::mutex> lock(state->doneMutex);
            state->doneCv.wait(lock, [&]() {
                return state->doneChunks.load(std::memory_order_acquire) >= chunkCount;
            });
        }
    }

    if (state->firstException) {
        std::rethrow_exception(state->firstException);
    }
}

} // namespace vipterra
