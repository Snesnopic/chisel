//
// Created by Giuseppe Francione on 24/12/26.
//

/**
 * @file openjpeg_threads.cpp
 * @brief OpenJPEG's thread.c on top of ThreadPool: its jobs share the workers and see stop requests.
 */

#include "../../include/thread_pool.hpp"
#include <algorithm>
#include <memory>
#include <mutex>
#include <new>
#include <utility>
#include <vector>

extern "C" {
#include "openjpeg.h"
#include "thread.h"
void opj_free(void* ptr);
}

struct opj_mutex_t {
    std::mutex mutex;
};

// what a job keeps for the next one on the same thread: the code-block coder's buffers
struct opj_tls_t {
    struct Value {
        int key;
        void* value;
        opj_tls_free_func free;
    };
    std::vector<Value> values;

    opj_tls_t() = default;
    opj_tls_t(const opj_tls_t&) = delete;
    opj_tls_t& operator=(const opj_tls_t&) = delete;
    ~opj_tls_t() {
        for (const Value& v : values) {
            if (v.free) v.free(v.value);
        }
    }
};

// jobs are kept until openjpeg waits for them, then run as one parallel loop
struct opj_thread_pool_t {
    struct Job {
        opj_job_fn run;
        void* data;
        bool block;
    };
    std::vector<Job> jobs;
    std::vector<std::unique_ptr<opj_tls_t>> idle;
    std::mutex mutex;
};

namespace {

using Job = opj_thread_pool_t::Job;

std::size_t pool_size() {
    const chisel::ThreadPool* pool = chisel::ThreadPool::current();
    return pool ? pool->size() : 1;
}

void run_job(const Job& job, opj_tls_t* tls) {
    // code blocks take nearly all the time, and a plain struct is all their jobs own
    if (job.block && chisel::stop_requested()) {
        opj_free(job.data);
    } else {
        job.run(job.data, tls);
    }
}

void run_jobs(opj_thread_pool_t* tp, const std::vector<Job>& jobs, const std::size_t begin, const std::size_t end) {
    std::unique_ptr<opj_tls_t> tls;
    {
        std::scoped_lock lock(tp->mutex);
        if (!tp->idle.empty()) {
            tls = std::move(tp->idle.back());
            tp->idle.pop_back();
        }
    }
    if (!tls) tls = std::make_unique<opj_tls_t>();
    for (std::size_t i = begin; i < end; ++i) run_job(jobs[i], tls.get());
    std::scoped_lock lock(tp->mutex);
    tp->idle.push_back(std::move(tls));
}

OPJ_BOOL submit(opj_thread_pool_t* tp, const Job& job) {
    if (pool_size() > 1) {
        tp->jobs.push_back(job);
    } else {
        run_jobs(tp, {job}, 0, 1);
    }
    return OPJ_TRUE;
}

} // namespace

extern "C" {

OPJ_BOOL OPJ_CALLCONV opj_has_thread_support(void) {
    // no threads of its own, OPJ_NUM_THREADS included
    return OPJ_FALSE;
}

int OPJ_CALLCONV opj_get_num_cpus(void) {
    return static_cast<int>(pool_size());
}

opj_mutex_t* opj_mutex_create(void) {
    return new (std::nothrow) opj_mutex_t;
}

void opj_mutex_lock(opj_mutex_t* mutex) {
    mutex->mutex.lock();
}

void opj_mutex_unlock(opj_mutex_t* mutex) {
    mutex->mutex.unlock();
}

void opj_mutex_destroy(opj_mutex_t* mutex) {
    delete mutex;
}

void* opj_tls_get(opj_tls_t* tls, const int key) {
    const auto it = std::ranges::find(tls->values, key, &opj_tls_t::Value::key);
    return it == tls->values.end() ? nullptr : it->value;
}

OPJ_BOOL opj_tls_set(opj_tls_t* tls, const int key, void* value, const opj_tls_free_func free_func) {
    const auto it = std::ranges::find(tls->values, key, &opj_tls_t::Value::key);
    if (it == tls->values.end()) {
        tls->values.push_back({key, value, free_func});
        return OPJ_TRUE;
    }
    if (it->free) it->free(it->value);
    *it = {key, value, free_func};
    return OPJ_TRUE;
}

opj_thread_pool_t* opj_thread_pool_create(int) {
    return new (std::nothrow) opj_thread_pool_t;
}

OPJ_BOOL opj_thread_pool_submit_job(opj_thread_pool_t* tp, const opj_job_fn job_fn, void* user_data) {
    return submit(tp, {job_fn, user_data, false});
}

// what t1.c calls in its place, by a definition in CMakeLists.txt
OPJ_BOOL chisel_opj_submit_block(opj_thread_pool_t* tp, const opj_job_fn job_fn, void* user_data) {
    return submit(tp, {job_fn, user_data, true});
}

void opj_thread_pool_wait_completion(opj_thread_pool_t* tp, int) {
    if (tp->jobs.empty()) return;
    const std::vector<Job> jobs = std::exchange(tp->jobs, {});
    const std::size_t groups = std::min(jobs.size(), pool_size() * 16);
    std::vector<char> done(groups);
    const auto run_group = [&](const std::size_t g) {
        run_jobs(tp, jobs, jobs.size() * g / groups, jobs.size() * (g + 1) / groups);
        done[g] = 1;
    };
    try {
        chisel::run_parallel(groups, run_group);
    } catch (const chisel::Interrupted&) {
        // every job owns memory, so the ones the stop skipped still have to end
        for (std::size_t g = 0; g < groups; ++g) {
            if (!done[g]) run_group(g);
        }
    }
}

int opj_thread_pool_get_thread_count(opj_thread_pool_t*) {
    return static_cast<int>(pool_size());
}

void opj_thread_pool_destroy(opj_thread_pool_t* tp) {
    if (!tp) return;
    opj_thread_pool_wait_completion(tp, 0);
    delete tp;
}

} // extern "C"
