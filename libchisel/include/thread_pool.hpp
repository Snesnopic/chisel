//
// Created by Giuseppe Francione on 18/09/25.
//

/**
 * @file thread_pool.hpp
 * @brief Fixed-size ThreadPool with cooperative cancellation and nested parallel_for() work sharing.
 *
 * This file contains the ThreadPool class used by ProcessorExecutor
 * to parallelize file processing tasks.
 */

#ifndef CHISEL_THREAD_POOL_HPP
#define CHISEL_THREAD_POOL_HPP

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>
#include <mutex>
#include <condition_variable>
#include <functional>
#include <future>
#include <thread>
#include <atomic>
#include <exception>

namespace chisel {

// custom stop token to replace std::stop_token
/**
 * @brief Lightweight read-only view of a ThreadPool's atomic stop flag for cooperative cancellation.
 */
class stop_token {
    const std::atomic<bool>* stop_flag_{nullptr};
public:
    stop_token() = default;
    explicit stop_token(const std::atomic<bool>* flag) : stop_flag_(flag) {}

    /// @brief Reports whether cancellation has been requested (acquire load).
    [[nodiscard]] bool stop_requested() const noexcept {
        return stop_flag_ && stop_flag_->load(std::memory_order_acquire);
    }
};

/**
 * @brief Exception thrown when a parallel_for() loop is aborted by a stop request.
 */
struct Interrupted {};

/**
 * @brief A task's place among those waiting: lower rank first, then higher cost, then larger size, then first come.
 */
struct TaskOrder {
    unsigned rank = 0;
    std::uintmax_t cost = 0;
    std::uintmax_t size = 0;
};

/**
 * @brief Fixed-size worker pool with priority queuing, cooperative stop, and nested parallel_for().
 *
 * @details This pool uses std::thread internally. It handles joining on
 * destruction and supports cooperative cancellation via a custom stop_token.
 * Tasks enqueued should accept a `stop_token` as their argument. A running
 * task can split its own work with parallel_for(): workers with no task waiting
 * pick up those iterations, since separate tasks keep the workers busier than
 * the parts of one.
 */
class ThreadPool {
public:
    /**
     * @brief Starts the worker thread pool (defaults to hardware_concurrency() / 2, minimum 1).
     * @param threads The number of worker threads to create. Defaults to
     * half the hardware concurrency, or 1 if that's zero.
     */
    explicit ThreadPool(unsigned threads = std::thread::hardware_concurrency() / 2);

    /**
     * @brief Sets the stop flag, wakes workers, and joins all worker threads.
     */
    ~ThreadPool();

    /**
     * @brief Queues a task accepting stop_token at the place @p order gives it and returns its future.
     *
     * The task must be a callable that accepts a `stop_token`.
     *
     * @tparam F The type of the callable task.
     * @param f The task to execute.
     * @param order Its place among the tasks waiting.
     * @return A std::future representing the eventual result of the task.
     * @throws std::runtime_error if enqueue is called on a stopped pool.
     */
    template<class F>
    auto enqueue(F&& f, const TaskOrder& order = {}) -> std::future<std::invoke_result_t<F, stop_token>> {
        using return_type = std::invoke_result_t<F, stop_token>;
        auto task = std::make_shared<std::packaged_task<return_type(stop_token)>>(
            std::forward<F>(f)
        );
        auto result = task->get_future();
        {
            std::unique_lock lock(queue_mutex_);
            if (stop_flag_.load(std::memory_order_acquire)) {
                throw std::runtime_error("enqueue on stopped ThreadPool");
            }
            tasks_.push_back({.order=order, .sequence=next_sequence_++, .run=[task](stop_token st) { (*task)(st); }});
            std::ranges::push_heap(tasks_, runs_later);
            ++pending_;
        }
        condition_.notify_one();
        return result;
    }

    /**
     * @brief Blocks until all queued and running tasks have completed.
     */
    void wait_idle();

    /**
     * @brief Executes @p body(i) for i in [0, n), sharing work with idle pool workers when called on a worker.
     *
     * @details Called from one of this pool's tasks, the iterations are shared with idle workers, and the
     * caller runs iterations itself rather than block while any are left; it can be nested. Called from
     * anywhere else, or in a pool of one, the iterations run in order on the calling thread. The first
     * exception an iteration throws is rethrown after all of them are done; iterations not started when
     * a stop is requested are skipped, and Interrupted is thrown.
     */
    void parallel_for(std::size_t n, const std::function<void(std::size_t)>& body);

    /**
     * @brief C-callback wrapper around parallel_for() that suppresses Interrupted exceptions.
     */
    static void parallel_for_c(void* pool, std::size_t n, void (*body)(void* arg, std::size_t i), void* arg);

    /**
     * @brief Reports whether a stop has been requested on this pool (acquire load).
     */
    [[nodiscard]] bool stop_requested() const noexcept { return stop_flag_.load(std::memory_order_acquire); }

    /**
     * @brief C-callable wrapper returning 1 if the pool has a stop requested, or 0 otherwise.
     */
    static int stop_requested_c(void* pool);

    /**
     * @brief Returns the ThreadPool owning the calling worker thread, or nullptr outside any worker.
     */
    [[nodiscard]] static ThreadPool* current() noexcept;

    /**
     * @brief Returns the number of worker threads owned by this pool.
     */
    [[nodiscard]] std::size_t size() const noexcept { return workers_.size(); }

    /**
     * @brief Sets the stop flag, discards all unstarted queued tasks, and wakes workers and wait_idle().
     *
     * Pending tasks that have not started will be discarded.
     * Tasks currently running will be notified via their stop_token.
     */
    void request_stop();

private:
    /**
     * @brief Stack-allocated coordination state for one active parallel_for() invocation.
     */
    struct LoopGroup {
        const std::function<void(std::size_t)>* body = nullptr;
        std::size_t n = 0;
        unsigned depth = 0;               ///< How many loops deep its iterations are
        std::atomic<std::size_t> next{0}; ///< Next iteration to claim
        std::size_t done = 0;             ///< Finished iterations, guarded by queue_mutex_
        std::exception_ptr error;         ///< First exception thrown, guarded by queue_mutex_
        bool skipped = false;             ///< Whether an iteration was skipped for a stop, guarded by queue_mutex_
    };

    /**
     * @brief A task waiting for a worker.
     */
    struct QueuedTask {
        TaskOrder order;
        std::uint64_t sequence = 0; ///< Tells tasks of the same order apart, first come first
        std::function<void(stop_token)> run;
    };

    /// @brief Heap order of tasks_: whether @p a runs after @p b.
    static bool runs_later(const QueuedTask& a, const QueuedTask& b) {
        if (a.order.rank != b.order.rank) return a.order.rank > b.order.rank;
        if (a.order.cost != b.order.cost) return a.order.cost < b.order.cost;
        if (a.order.size != b.order.size) return a.order.size < b.order.size;
        return a.sequence > b.sequence;
    }

    /**
     * @brief Claims and executes one iteration from the most recently pushed LoopGroup at least @p depth loops deep.
     * @param lock A lock on queue_mutex_, released while the iteration runs.
     * @param depth 0 for a worker with nothing else to do, else the depth of the loop the caller waits for.
     * @return true if an iteration ran.
     */
    bool help_one(std::unique_lock<std::mutex>& lock, unsigned depth);

    std::mutex queue_mutex_;                ///< Protects tasks_, pending_ and groups_
    std::condition_variable condition_;     ///< Notifies workers of new tasks or stop requests
    std::condition_variable idle_cv_;       ///< Notifies wait_idle() when pending_ is zero
    std::vector<QueuedTask> tasks_;         ///< The tasks waiting, a heap with the next one to run first
    std::uint64_t next_sequence_ = 0;       ///< Sequence number of the next task queued
    std::vector<std::thread> workers_;      ///< The worker threads
    std::size_t pending_{0};                     ///< Number of tasks enqueued or running
    std::atomic<bool> stop_flag_{false};    ///< Flag to signal workers to stop
    std::vector<LoopGroup*> groups_;        ///< Open parallel_for() loops, newest last
    std::condition_variable group_cv_;      ///< Notifies parallel_for() callers of finished or new iterations
};

/**
 * @brief parallel_for() on the pool running the calling thread; outside a pool, the iterations run in order.
 */
void run_parallel(std::size_t n, const std::function<void(std::size_t)>& body);

/**
 * @brief Whether a stop has been requested on the pool running the calling thread; false outside a pool.
 */
[[nodiscard]] bool stop_requested() noexcept;

/**
 * @brief Throws Interrupted once a stop is requested on the pool running the calling thread.
 */
void check_stop();

} // namespace chisel

#endif // CHISEL_THREAD_POOL_HPP