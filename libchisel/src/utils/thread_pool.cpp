//
// Created by Giuseppe Francione on 19/09/25.
//

#include "../../include/thread_pool.hpp"
#include "logger.hpp"
#include "log_sink.hpp"
#include <algorithm>
#include <utility>


namespace chisel {

namespace {
thread_local ThreadPool* t_current_pool = nullptr;
// how many loops the iteration this thread runs is inside of, 0 in a task's own code
thread_local unsigned t_depth = 0;

// runs one iteration of a loop that deep
std::exception_ptr run_iteration(const std::function<void(std::size_t)>& body, const std::size_t i, const unsigned depth) {
    const unsigned outside = std::exchange(t_depth, depth);
    std::exception_ptr error;
    try {
        body(i);
    } catch (...) {
        error = std::current_exception();
    }
    t_depth = outside;
    return error;
}
}

ThreadPool* ThreadPool::current() noexcept {
    return t_current_pool;
}

void run_parallel(const std::size_t n, const std::function<void(std::size_t)>& body) {
    if (ThreadPool* pool = ThreadPool::current()) {
        pool->parallel_for(n, body);
    } else {
        for (std::size_t i = 0; i < n; ++i) body(i);
    }
}

bool stop_requested() noexcept {
    const ThreadPool* pool = ThreadPool::current();
    return pool != nullptr && pool->stop_requested();
}

void check_stop() {
    if (stop_requested()) throw Interrupted{};
}

ThreadPool::ThreadPool(unsigned threads) {
    if (threads == 0) threads = 1;
    workers_.reserve(threads);
    for (unsigned i = 0; i < threads; ++i) {
        workers_.emplace_back([this]() {
            t_current_pool = this;
            const stop_token st(&stop_flag_);
            for (;;) {
                std::function<void(stop_token)> task;
                {
                    std::unique_lock lock(queue_mutex_);
                    condition_.wait(lock, [this] {
                        return stop_flag_.load(std::memory_order_acquire) || !tasks_.empty() || !groups_.empty();
                    });

                    // waiting tasks come first, so that each gets going; loops get the workers left over
                    if (tasks_.empty() && help_one(lock, 0)) {
                        continue;
                    }

                    if (stop_flag_.load(std::memory_order_acquire) && tasks_.empty()) {
                        return;
                    }
                    if (tasks_.empty()) {
                        continue;
                    }

                    std::ranges::pop_heap(tasks_, runs_later);
                    task = std::move(tasks_.back().run);
                    tasks_.pop_back();
                }

                struct PendingGuard {
                    std::size_t &pending;
                    std::mutex &mtx;
                    std::condition_variable &cv;
                    ~PendingGuard() {
                        std::scoped_lock lock(mtx);
                        if (pending > 0) --pending;
                        cv.notify_all();
                    }
                } guard{.pending=pending_, .mtx=queue_mutex_, .cv=idle_cv_};

                try {
                    task(st);
                } catch (const std::exception& e) {
                    Logger::log(LogLevel::Error, std::string("Unhandled exception in thread pool: ") + e.what());
                } catch (...) {
                    Logger::log(LogLevel::Error, "Unhandled non-standard exception in thread pool");
                }
            }
        });
    }
}

bool ThreadPool::help_one(std::unique_lock<std::mutex>& lock, const unsigned depth) {
    std::erase_if(groups_, [](const LoopGroup* g) { return g->next.load() >= g->n; });
    const auto newest = std::find_if(groups_.rbegin(), groups_.rend(), [depth](const LoopGroup* g) { return g->depth >= depth; });
    if (newest == groups_.rend()) return false;
    LoopGroup* group = *newest;
    const std::size_t i = group->next.fetch_add(1);
    // the caller keeps the group alive until this iteration counts as done
    lock.unlock();
    const bool skip = stop_requested();
    const std::exception_ptr error = skip ? nullptr : run_iteration(*group->body, i, group->depth);
    lock.lock();
    if (error && !group->error) group->error = error;
    group->skipped |= skip;
    ++group->done;
    group_cv_.notify_all();
    return true;
}

void ThreadPool::parallel_for(const std::size_t n, const std::function<void(std::size_t)>& body) {
    if (current() != this || workers_.size() < 2 || n < 2) {
        for (std::size_t i = 0; i < n; ++i) {
            check_stop();
            body(i);
        }
        return;
    }

    LoopGroup group;
    group.body = &body;
    group.n = n;
    group.depth = t_depth + 1;
    std::unique_lock lock(queue_mutex_);
    groups_.push_back(&group);
    condition_.notify_all();
    group_cv_.notify_all();

    const auto claimable = [&] {
        return std::ranges::any_of(groups_, [&](const LoopGroup* g) { return g->depth >= group.depth && g->next.load() < g->n; });
    };
    while (group.done < n) {
        if (const std::size_t i = group.next.fetch_add(1); i < n) {
            lock.unlock();
            const bool skip = stop_requested();
            const std::exception_ptr error = skip ? nullptr : run_iteration(body, i, group.depth);
            lock.lock();
            if (error && !group.error) group.error = error;
            group.skipped |= skip;
            ++group.done;
            continue;
        }
        // the last iterations run elsewhere: help meanwhile, never with new tasks or loops further out, which can take far longer
        if (help_one(lock, group.depth)) continue;
        group_cv_.wait(lock, [&] { return group.done == n || claimable(); });
    }
    std::erase(groups_, &group);
    lock.unlock();
    if (group.error) std::rethrow_exception(group.error);
    if (group.skipped) throw Interrupted{};
}

void ThreadPool::parallel_for_c(void* pool, const std::size_t n, void (*body)(void*, std::size_t), void* arg) {
    try {
        static_cast<ThreadPool*>(pool)->parallel_for(n, [body, arg](const std::size_t i) { body(arg, i); });
    } catch (const Interrupted&) {
        // an exception can't cross the C library's frames; it checks stop_requested_c() on its own
    }
}

int ThreadPool::stop_requested_c(void* pool) {
    return static_cast<ThreadPool*>(pool)->stop_requested() ? 1 : 0;
}

void ThreadPool::request_stop() {
    {
        std::unique_lock lock(queue_mutex_);
        stop_flag_.store(true, std::memory_order_release);
        pending_ -= std::min(pending_, tasks_.size());
        tasks_.clear();
    }
    condition_.notify_all();
    idle_cv_.notify_all();
}

void ThreadPool::wait_idle() {
    std::unique_lock lock(queue_mutex_);
    idle_cv_.wait(lock, [this] {
        return pending_ == 0 && tasks_.empty();
    });
}

ThreadPool::~ThreadPool() {
    {
        std::unique_lock lock(queue_mutex_);
        stop_flag_.store(true, std::memory_order_release);
    }
    condition_.notify_all();

    for (auto& worker : workers_) {
        if (worker.joinable()) {
            worker.join();
        }
    }
}

} // namespace chisel