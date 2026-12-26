#pragma once
/**
 * @file JobSystem.h
 * @brief 全局持久化工作线程池与调用线程协同 ParallelFor 调度器
 * @details
 *  设计要点：
 *   - 进程级复用线程池（worker 数量默认 clamp(hw-1, 1, 12)），消除各子系统自建线程导致的过度订阅；
 *   - 支持 Submit 返回 std::future<R>、HelpExecuteOne 窃取执行（防嵌套等待死锁）与 ParallelFor；
 *   - ParallelFor 让调用线程同步参与分块计算，降低延迟并天然支持零工作线程回退。
 */

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <mutex>
#include <queue>
#include <thread>
#include <type_traits>
#include <vector>

namespace vipterra {

class JobSystem {
public:
    static JobSystem& Instance();

    /// 初始化线程池（workerCount == 0 时自动选择 clamp(hw-1, 1, 12)）
    void Initialize(std::uint32_t workerCount = 0);

    /// 安全停止全部工作线程并清空队列
    void Shutdown();

    bool IsInitialized() const noexcept { return m_initialized.load(std::memory_order_acquire); }
    std::uint32_t GetWorkerCount() const noexcept { return m_workerCount.load(std::memory_order_acquire); }

    /// 向全局队列提交任务并返回 future
    template <typename Fn>
    auto Submit(Fn&& fn) -> std::future<std::invoke_result_t<std::decay_t<Fn>>> {
        using R = std::invoke_result_t<std::decay_t<Fn>>;
        EnsureStarted();

        auto task = std::make_shared<std::packaged_task<R()>>(std::forward<Fn>(fn));
        std::future<R> fut = task->get_future();
        Enqueue([task = std::move(task)]() { (*task)(); });
        return fut;
    }

    /// 协助从队列弹出并执行一个任务（若队列空立即返回 false）
    bool HelpExecuteOne();

    /// 调用线程协同执行 [0, count) 区间并按 grainSize 分块；捕获并重抛工作线程首个异常
    void ParallelFor(
        std::size_t count,
        std::size_t grainSize,
        const std::function<void(std::size_t begin, std::size_t end)>& fn
    );

private:
    JobSystem() = default;
    ~JobSystem();

    JobSystem(const JobSystem&) = delete;
    JobSystem& operator=(const JobSystem&) = delete;

    void EnsureStarted();
    void Enqueue(std::function<void()> task);
    void WorkerLoop();

    std::atomic<bool> m_initialized{false};
    std::atomic<bool> m_stopping{false};
    std::atomic<std::uint32_t> m_workerCount{0};

    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::queue<std::function<void()>> m_tasks;
    std::vector<std::thread> m_workers;
};

} // namespace vipterra
