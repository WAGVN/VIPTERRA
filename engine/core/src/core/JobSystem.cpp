/**
 * @file JobSystem.cpp
 * @brief 全局持久化工作线程池（三级优先级队列、零 future 派发、JobGraph DAG 与 ParallelFor）
 */

#include "vipterra/core/JobSystem.h"
#include "vipterra/core/Log.h"

#include <algorithm>
#include <exception>
#include <memory>

namespace vipterra {

namespace {
inline thread_local bool t_isJobWorkerThread = false;

void SafeInvokeJobTask(const std::function<void()>& fn) {
    if (!fn) return;
    try {
        fn();
    } catch (const std::exception& ex) {
        VIPTERRA_LOG_ERROR("JobSystem", "Worker task threw exception: ", ex.what());
    } catch (...) {
        VIPTERRA_LOG_ERROR("JobSystem", "Worker task threw unknown exception");
    }
}
} // namespace

JobSystem& JobSystem::Instance() {
    static JobSystem s_instance;
    return s_instance;
}

JobSystem::~JobSystem() {
    Shutdown();
}

void JobSystem::Initialize(std::uint32_t workerCount) {
    std::lock_guard<std::mutex> lifeLock(m_lifecycleMutex);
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
    std::lock_guard<std::mutex> lifeLock(m_lifecycleMutex);
    std::vector<std::thread> workersToJoin;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_initialized.load(std::memory_order_relaxed)) return;
        m_stopping.store(true, std::memory_order_release);
        m_initialized.store(false, std::memory_order_release);
        m_workerCount.store(0, std::memory_order_release);
        workersToJoin.swap(m_workers);
    }
    m_cv.notify_all();
    m_waitCv.notify_all();
    for (auto& w : workersToJoin) {
        if (w.joinable()) {
            w.join();
        }
    }
    // 兜底排空（若存在在关闭临界窗口加入或仅剩单线程未完成项），确保 zero future/counter 悬挂
    std::function<void()> leftover;
    while (true) {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!PopNextTaskLocked(leftover, JobPriority::Low)) break;
        }
        SafeInvokeJobTask(leftover);
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stopping.store(false, std::memory_order_release);
    }
}

bool JobSystem::Enqueue(JobPriority priority, std::function<void()> task) {
    const std::size_t qIdx = std::min<std::size_t>(2u, static_cast<std::size_t>(priority));
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stopping.load(std::memory_order_relaxed)) return false;
        m_priorityQueues[qIdx].push_back(std::move(task));
    }
    m_cv.notify_one();
    return true;
}

bool JobSystem::Dispatch(JobPriority priority, std::function<void()> fn, std::atomic<int>* counter) {
    if (!fn) return false;
    EnsureStarted();
    if (counter) {
        counter->fetch_add(1, std::memory_order_acq_rel);
        const bool queued = Enqueue(priority, [this, fn = std::move(fn), counter]() {
            SafeInvokeJobTask(fn);
            if (counter->fetch_sub(1, std::memory_order_acq_rel) == 1) {
                std::lock_guard<std::mutex> lock(m_waitMutex);
                m_waitCv.notify_all();
            }
        });
        if (!queued) {
            if (counter->fetch_sub(1, std::memory_order_acq_rel) == 1) {
                std::lock_guard<std::mutex> lock(m_waitMutex);
                m_waitCv.notify_all();
            }
            return false;
        }
        return true;
    }
    return Enqueue(priority, std::move(fn));
}

bool JobSystem::DispatchBatch(JobPriority priority, std::vector<std::function<void()>>& tasks, std::atomic<int>* counter) {
    if (tasks.empty()) return true;
    EnsureStarted();
    const std::size_t qIdx = std::min<std::size_t>(2u, static_cast<std::size_t>(priority));
    if (counter) {
        counter->fetch_add(static_cast<int>(tasks.size()), std::memory_order_acq_rel);
    }
    bool notifyZero = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stopping.load(std::memory_order_relaxed)) {
            if (counter) {
                if (counter->fetch_sub(static_cast<int>(tasks.size()), std::memory_order_acq_rel) == static_cast<int>(tasks.size())) {
                    notifyZero = true;
                }
            }
            if (notifyZero) {
                std::lock_guard<std::mutex> wlock(m_waitMutex);
                m_waitCv.notify_all();
            }
            return false;
        }
        auto& q = m_priorityQueues[qIdx];
        for (auto& t : tasks) {
            if (!t) {
                if (counter && counter->fetch_sub(1, std::memory_order_acq_rel) == 1) {
                    notifyZero = true;
                }
                continue;
            }
            if (counter) {
                q.push_back([this, fn = std::move(t), counter]() {
                    SafeInvokeJobTask(fn);
                    if (counter->fetch_sub(1, std::memory_order_acq_rel) == 1) {
                        std::lock_guard<std::mutex> lk(m_waitMutex);
                        m_waitCv.notify_all();
                    }
                });
            } else {
                q.push_back(std::move(t));
            }
        }
    }
    if (notifyZero) {
        std::lock_guard<std::mutex> wlock(m_waitMutex);
        m_waitCv.notify_all();
    }
    m_cv.notify_all();
    return true;
}

void JobSystem::WaitCounter(std::atomic<int>& counter) {
    // 主线程仅协助 High/Normal，避免窃取后台 Low 优先级长任务造成帧毛刺；工作线程与单核兜底协助全优先级防嵌套死锁
    const JobPriority maxHelpPrio = (t_isJobWorkerThread || m_workerCount.load(std::memory_order_acquire) <= 1u)
        ? JobPriority::Low
        : JobPriority::Normal;
    while (counter.load(std::memory_order_acquire) > 0) {
        if (!HelpExecuteOne(maxHelpPrio)) {
            std::unique_lock<std::mutex> lock(m_waitMutex);
            m_waitCv.wait_for(lock, std::chrono::microseconds(50), [&]() {
                return counter.load(std::memory_order_acquire) <= 0;
            });
        }
    }
}

bool JobSystem::PopNextTaskLocked(std::function<void()>& outTask, JobPriority maxPriority) {
    const std::size_t maxIdx = std::min<std::size_t>(2u, static_cast<std::size_t>(maxPriority));
    for (std::size_t i = 0; i <= maxIdx; ++i) {
        auto& q = m_priorityQueues[i];
        if (!q.empty()) {
            outTask = std::move(q.front());
            q.pop_front();
            return true;
        }
    }
    return false;
}

void JobSystem::WorkerLoop() {
    t_isJobWorkerThread = true;
    for (;;) {
        std::function<void()> task;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_cv.wait(lock, [this]() {
                if (m_stopping.load(std::memory_order_acquire)) return true;
                for (const auto& q : m_priorityQueues) {
                    if (!q.empty()) return true;
                }
                return false;
            });
            if (!PopNextTaskLocked(task, JobPriority::Low)) {
                if (m_stopping.load(std::memory_order_acquire)) {
                    t_isJobWorkerThread = false;
                    return;
                }
                continue;
            }
        }
        SafeInvokeJobTask(task);
    }
}

bool JobSystem::HelpExecuteOne(JobPriority maxPriority) {
    std::function<void()> task;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!PopNextTaskLocked(task, maxPriority)) return false;
    }
    SafeInvokeJobTask(task);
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

    const std::size_t dispatches = std::min<std::size_t>(chunkCount - 1, workers);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_stopping.load(std::memory_order_relaxed)) {
            for (std::size_t i = 0; i < dispatches; ++i) {
                m_priorityQueues[0].push_back(runChunks);
            }
        }
    }
    m_cv.notify_all();

    runChunks();

    while (state->doneChunks.load(std::memory_order_acquire) < chunkCount) {
        if (!HelpExecuteOne(JobPriority::Normal)) {
            std::unique_lock<std::mutex> lock(state->doneMutex);
            state->doneCv.wait_for(lock, std::chrono::microseconds(50), [&]() {
                return state->doneChunks.load(std::memory_order_acquire) >= chunkCount;
            });
        }
    }

    if (state->firstException) {
        std::rethrow_exception(state->firstException);
    }
}

JobGraph::NodeId JobGraph::AddNode(std::string name, std::function<void()> task, JobPriority priority) {
    const NodeId id = static_cast<NodeId>(m_nodes.size());
    Node n;
    n.name = std::move(name);
    n.task = std::move(task);
    n.priority = priority;
    m_nodes.push_back(std::move(n));
    return id;
}

bool JobGraph::AddDependency(NodeId before, NodeId after) {
    if (before >= m_nodes.size() || after >= m_nodes.size() || before == after) return false;
    m_nodes[before].dependents.push_back(after);
    ++m_nodes[after].inDegree;
    return true;
}

void JobGraph::Clear() {
    m_nodes.clear();
}

bool JobGraph::Execute(JobSystem& js) {
    const std::size_t n = m_nodes.size();
    if (n == 0) return true;

    // Kahn 拓扑校验，拒绝有环图
    std::vector<std::uint32_t> deg(n);
    std::vector<NodeId> queue;
    queue.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        deg[i] = m_nodes[i].inDegree;
        if (deg[i] == 0) queue.push_back(static_cast<NodeId>(i));
    }
    std::size_t visited = 0;
    std::size_t qHead = 0;
    while (qHead < queue.size()) {
        const NodeId u = queue[qHead++];
        ++visited;
        for (NodeId v : m_nodes[u].dependents) {
            if (--deg[v] == 0) queue.push_back(v);
        }
    }
    if (visited != n) {
        return false; // 检测到依赖环
    }

    struct GraphState {
        std::vector<std::atomic<std::uint32_t>> remainingDeps;
        std::atomic<int> remainingNodes{0};
        std::mutex excMutex;
        std::exception_ptr firstException;
        std::mutex doneMutex;
        std::condition_variable doneCv;
        std::function<void(NodeId)> scheduleNode;
        explicit GraphState(std::size_t count) : remainingDeps(count), remainingNodes(static_cast<int>(count)) {}
    };

    auto state = std::make_shared<GraphState>(n);
    std::vector<NodeId> roots;
    for (std::size_t i = 0; i < n; ++i) {
        state->remainingDeps[i].store(m_nodes[i].inDegree, std::memory_order_relaxed);
        if (m_nodes[i].inDegree == 0) {
            roots.push_back(static_cast<NodeId>(i));
        }
    }

    auto runNode = [this, state](NodeId id) {
        if (m_nodes[id].task) {
            try {
                m_nodes[id].task();
            } catch (const std::exception& ex) {
                VIPTERRA_LOG_ERROR("JobGraph", "Node '", m_nodes[id].name, "' threw exception: ", ex.what());
                std::lock_guard<std::mutex> elock(state->excMutex);
                if (!state->firstException) state->firstException = std::current_exception();
            } catch (...) {
                VIPTERRA_LOG_ERROR("JobGraph", "Node '", m_nodes[id].name, "' threw unknown exception");
                std::lock_guard<std::mutex> elock(state->excMutex);
                if (!state->firstException) state->firstException = std::current_exception();
            }
        }
        for (NodeId dep : m_nodes[id].dependents) {
            if (state->remainingDeps[dep].fetch_sub(1, std::memory_order_acq_rel) == 1) {
                if (state->scheduleNode) {
                    state->scheduleNode(dep);
                }
            }
        }
        if (state->remainingNodes.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            std::lock_guard<std::mutex> lk(state->doneMutex);
            state->doneCv.notify_all();
        }
    };

    state->scheduleNode = [this, &js, runNode](NodeId id) {
        if (!js.Dispatch(m_nodes[id].priority, [runNode, id]() { runNode(id); }, nullptr)) {
            // 派发被拒绝时直接在当前线程内联执行，防止 remainingNodes 永久悬挂
            runNode(id);
        }
    };

    for (NodeId r : roots) {
        state->scheduleNode(r);
    }
    while (state->remainingNodes.load(std::memory_order_acquire) > 0) {
        const JobPriority maxHelp = (t_isJobWorkerThread || js.GetWorkerCount() <= 1u)
            ? JobPriority::Low
            : JobPriority::Normal;
        if (!js.HelpExecuteOne(maxHelp)) {
            std::unique_lock<std::mutex> lk(state->doneMutex);
            state->doneCv.wait_for(lk, std::chrono::microseconds(50), [&]() {
                return state->remainingNodes.load(std::memory_order_acquire) <= 0;
            });
        }
    }
    state->scheduleNode = nullptr;
    if (state->firstException) {
        std::rethrow_exception(state->firstException);
    }
    return true;
}

} // namespace vipterra
