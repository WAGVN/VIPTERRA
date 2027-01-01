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

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

namespace vipterra {

enum class JobPriority : std::uint8_t {
    High   = 0,
    Normal = 1,
    Low    = 2
};

class JobSystem {
public:
    static JobSystem& Instance();

    /// 初始化线程池（workerCount == 0 时自动选择 clamp(hw-1, 1, 12)）
    void Initialize(std::uint32_t workerCount = 0);

    /// 安全停止全部工作线程并清空队列
    void Shutdown();

    bool IsInitialized() const noexcept { return m_initialized.load(std::memory_order_acquire); }
    std::uint32_t GetWorkerCount() const noexcept { return m_workerCount.load(std::memory_order_acquire); }

    /// 零 future 分配的无锁计数器派发（支持 High / Normal / Low 三级优先级，停止期返回 false）
    bool Dispatch(JobPriority priority, std::function<void()> fn, std::atomic<int>* counter = nullptr);

    /// 单锁批量派发多个任务（消除 Jolt 等高频物理作业的逐个加锁与 future 分配；停止期返回 false）
    bool DispatchBatch(JobPriority priority, std::vector<std::function<void()>>& tasks, std::atomic<int>* counter = nullptr);

    /// 协同等待计数器归零（等待期间调用线程协助消费队列，杜绝嵌套等待死锁）
    void WaitCounter(std::atomic<int>& counter);

    /// 向全局队列提交任务并返回 future（默认 Normal 优先级）
    template <typename Fn>
    auto Submit(Fn&& fn, JobPriority priority = JobPriority::Normal) -> std::future<std::invoke_result_t<std::decay_t<Fn>>> {
        using R = std::invoke_result_t<std::decay_t<Fn>>;
        EnsureStarted();

        auto task = std::make_shared<std::packaged_task<R()>>(std::forward<Fn>(fn));
        std::future<R> fut = task->get_future();
        if (!Enqueue(priority, [task]() { (*task)(); })) {
            (*task)();
        }
        return fut;
    }

    /// 协助从高到指定优先级队列弹出并执行一个任务（若全空立即返回 false）
    bool HelpExecuteOne(JobPriority maxPriority = JobPriority::Low);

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
    bool Enqueue(JobPriority priority, std::function<void()> task);
    bool PopNextTaskLocked(std::function<void()>& outTask, JobPriority maxPriority = JobPriority::Low);
    void WorkerLoop();

    std::atomic<bool> m_initialized{false};
    std::atomic<bool> m_stopping{false};
    std::atomic<std::uint32_t> m_workerCount{0};

    std::mutex m_lifecycleMutex;
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::mutex m_waitMutex;
    std::condition_variable m_waitCv;
    std::array<std::deque<std::function<void()>>, 3> m_priorityQueues;
    std::vector<std::thread> m_workers;
};

/// 显式有向无环图（DAG）作业调度器：保证依赖拓扑序的同时最大化并发执行
class JobGraph {
public:
    using NodeId = std::uint32_t;

    NodeId AddNode(std::string name, std::function<void()> task, JobPriority priority = JobPriority::Normal);
    bool AddDependency(NodeId before, NodeId after);
    bool Execute(JobSystem& js = JobSystem::Instance());
    void Clear();

private:
    struct Node {
        std::string name;
        std::function<void()> task;
        JobPriority priority = JobPriority::Normal;
        std::uint32_t inDegree = 0;
        std::vector<NodeId> dependents;
    };
    std::vector<Node> m_nodes;
};

} // namespace vipterra
