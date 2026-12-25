//
// Created by Giuseppe Francione on 03/12/26.
//

#include "../../include/gpu.hpp"
#include "../../include/logger.hpp"
#include "../../include/thread_pool.hpp"
#include "gpu_backend.hpp"

extern "C" {
#include "../../../third_party/zopfli/src/zopfli/hash.h"
#include "../../../third_party/zopfli/src/zopfli/lz77.h"
#include "../../../third_party/zopfli/src/zopfli/util.h"
}

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace chisel::gpu {

namespace {

// Metal where there is one; OpenCL elsewhere, or when CHISEL_GPU_BACKEND=opencl asks for it (development)
detail::Backend* backend() {
    static detail::Backend* const instance = []() -> detail::Backend* {
        const bool want_opencl = detail::environment("CHISEL_GPU_BACKEND") == "opencl";
#ifdef CHISEL_GPU_HAS_METAL
        if (!want_opencl) {
            if (detail::Backend* metal = detail::metal_backend()) return metal;
        }
#endif
#ifdef CHISEL_GPU_HAS_OPENCL
        if (detail::Backend* opencl = detail::opencl_backend()) return opencl;
#endif
        (void)want_opencl;
        return nullptr;
    }();
    return instance;
}

// after a failure the GPU is left alone: a reset device fails everything sent after it
std::atomic<bool> failed{false};
std::atomic<bool> slot_busy[detail::kSlots];
std::atomic<bool> zopfli_on{false};

int take_slot() {
    for (int s = 0; s < detail::kSlots; ++s) {
        bool expected = false;
        if (slot_busy[s].compare_exchange_strong(expected, true)) return s;
    }
    return -1;
}

std::mutex slot_mutex;
std::condition_variable slot_freed;

// zopfli's searches take the GPU a tenth of a CPU thread's time: waiting for a slot beats searching on the CPU,
// unless the GPU stops answering
int wait_for_slot() {
    std::unique_lock lock(slot_mutex);
    int slot = -1;
    slot_freed.wait_for(lock, std::chrono::seconds(10), [&slot] { return (slot = take_slot()) >= 0; });
    return slot;
}

struct SlotRelease {
    int slot;
    ~SlotRelease() {
        {
            const std::lock_guard lock(slot_mutex);
            slot_busy[slot].store(false);
        }
        slot_freed.notify_one();
    }
};

using Clock = std::chrono::steady_clock;

// The GPU prices predictors next to the CPU threads. A thread finding every slot taken compares how long it would
// wait for its turn with how long the CPU takes, both from what this run measured per candidate-sample.
// CHISEL_GPU_PATIENCE (development) multiplies the wait: a higher value sends more work to the CPU.
struct PricingLoad {
    double sent = 0;       // candidate-samples waiting for a slot or in one
    double gpu_cost = 0;   // seconds a slot is held per candidate-sample, a moving average; 0 before the first
    double cpu_cost = 0;   // the least a CPU thread took, 0 before the first
};
PricingLoad load; // guarded by slot_mutex

// what this thread went to price on the CPU: its next call tells how long that took
struct CpuShare {
    Clock::time_point start;
    double work = 0;
};
thread_local CpuShare cpu_share;

double patience() {
    static const double value = [] {
        const auto text = detail::environment("CHISEL_GPU_PATIENCE");
        return text ? std::strtod(text->c_str(), nullptr) : 1.0;
    }();
    return value;
}

double seconds_since(const Clock::time_point start) {
    return std::chrono::duration<double>(Clock::now() - start).count();
}

// a slot for pricing work candidate-samples, or -1 when the CPU gets there first
int slot_for_pricing(const double work) {
    std::unique_lock lock(slot_mutex);
    if (cpu_share.work > 0) {
        // the time between two calls also holds other work, so the least seen is the closest
        const double cost = seconds_since(cpu_share.start) / cpu_share.work;
        load.cpu_cost = load.cpu_cost > 0 ? std::min(load.cpu_cost, cost) : cost;
        cpu_share.work = 0;
    }
    int slot = take_slot();
    if (slot < 0) {
        const double wait = (load.sent / detail::kSlots + work) * load.gpu_cost;
        if (load.gpu_cost > 0 && load.cpu_cost > 0 && wait * patience() < work * load.cpu_cost) {
            load.sent += work;
            slot_freed.wait_for(lock, std::chrono::seconds(10), [&slot] { return (slot = take_slot()) >= 0; });
            if (slot < 0) load.sent -= work;
        }
    } else {
        load.sent += work;
    }
    if (slot < 0) cpu_share = {Clock::now(), work};
    return slot;
}

void pricing_done(const double work, const double held) {
    const std::lock_guard lock(slot_mutex);
    load.sent -= work;
    const double cost = held / work;
    load.gpu_cost = load.gpu_cost > 0 ? load.gpu_cost * 0.9 + cost * 0.1 : cost;
}

void gpu_failed(const std::string& error) {
    if (!failed.exchange(true)) {
        Logger::log(LogLevel::Warning, "GPU work failed, the rest runs on the CPU: " + error, "GPU");
    }
}

bool prepared(detail::Backend* b) {
    std::string error;
    if (b->prepare(error)) return true;
    gpu_failed(error);
    return false;
}

// zopfli's own searches over the block, into a fresh cache: what the GPU has to match (CHISEL_GPU_VERIFY)
void zopfli_cpu_fill(const unsigned char* in, const std::size_t instart, const std::size_t inend,
                     std::vector<uint16_t>& length, std::vector<uint16_t>& dist, std::vector<uint8_t>& sublen) {
    ZopfliOptions options;
    ZopfliInitOptions(&options);
    ZopfliBlockState s;
    ZopfliInitBlockState(&options, instart, inend, 1, &s);
    ZopfliHash hash;
    ZopfliAllocHash(ZOPFLI_WINDOW_SIZE, &hash);
    ZopfliResetHash(ZOPFLI_WINDOW_SIZE, &hash);
    const std::size_t windowstart = instart > ZOPFLI_WINDOW_SIZE ? instart - ZOPFLI_WINDOW_SIZE : 0;
    ZopfliWarmupHash(in, windowstart, inend, &hash);
    for (std::size_t i = windowstart; i < instart; ++i) ZopfliUpdateHash(in, i, inend, &hash);
    unsigned short sl[259];
    unsigned short d = 0, l = 0;
    for (std::size_t i = instart; i < inend; ++i) {
        ZopfliUpdateHash(in, i, inend, &hash);
        ZopfliFindLongestMatch(&s, &hash, in, i, inend, ZOPFLI_MAX_MATCH, sl, &d, &l);
    }
    const std::size_t n = inend - instart;
    length.assign(s.lmc->length, s.lmc->length + n);
    dist.assign(s.lmc->dist, s.lmc->dist + n);
    sublen.assign(s.lmc->sublen, s.lmc->sublen + n * ZOPFLI_CACHE_LENGTH * 3);
    ZopfliCleanHash(&hash);
    ZopfliCleanBlockState(&s);
}

} // namespace

bool available() {
    return backend() != nullptr;
}

std::string device_name() {
    const detail::Backend* b = backend();
    return b != nullptr ? b->name() : std::string();
}

bool verify_requested() {
    static const bool verify = detail::environment("CHISEL_GPU_VERIFY").has_value();
    return verify;
}

bool price_lpc(const int32_t* shifted, const uint32_t bsize, const int64_t max_sum_abs_qc,
               const LpcCandidate* candidates, const std::size_t count, uint32_t* rice_out) {
    detail::Backend* b = backend();
    if (b == nullptr || failed.load(std::memory_order_relaxed)) return false;
    if (count == 0) return true;
    if (!prepared(b)) return false;
    const double samples = static_cast<double>(count) * bsize;
    const int slot = slot_for_pricing(samples);
    if (slot < 0) return false;
    const SlotRelease release{slot};
    struct Done {
        double work;
        Clock::time_point start = Clock::now();
        ~Done() { pricing_done(work, seconds_since(start)); }
    } const done{samples};

    // windows often quantize to the same predictor, which costs the same: each is priced once
    std::vector<LpcCandidate> unique;
    std::vector<uint32_t> unique_of(count);
    {
        unique.reserve(count);
        std::unordered_map<uint64_t, std::vector<uint32_t>> seen;
        seen.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            const LpcCandidate& c = candidates[i];
            uint64_t h = 1469598103934665603ull ^ uint64_t(uint32_t(c.order));
            h = (h ^ uint64_t(uint32_t(c.shift))) * 1099511628211ull;
            for (int j = 0; j < c.order; ++j) h = (h ^ uint64_t(uint32_t(c.qc[j]))) * 1099511628211ull;
            auto& slots = seen[h];
            uint32_t found = UINT32_MAX;
            for (const uint32_t u : slots) {
                const LpcCandidate& o = unique[u];
                if (o.order == c.order && o.shift == c.shift &&
                    std::memcmp(o.qc, c.qc, std::size_t(c.order) * sizeof(int32_t)) == 0) {
                    found = u;
                    break;
                }
            }
            if (found == UINT32_MAX) {
                found = uint32_t(unique.size());
                slots.push_back(found);
                unique.push_back(c);
            }
            unique_of[i] = found;
        }
    }
    std::vector<uint32_t> unique_rice(unique.size());
    const std::size_t todo = unique.size();
    // work sent at once stays short, since the system resets a GPU that holds the display back too long,
    // and the bit counts of a chunk take 16 KB per candidate
    constexpr std::size_t kSamplesPerDispatch = std::size_t{1} << 26;
    constexpr std::size_t kMaxChunk = 2048;
    const std::size_t chunk = std::clamp<std::size_t>(kSamplesPerDispatch / std::max<uint32_t>(bsize, 1), 64,
                                                      kMaxChunk);
    std::vector<int32_t> qc(chunk * 32);
    std::vector<detail::CandidateInfo> info(chunk);
    double seconds = 0;
    for (std::size_t first = 0; first < todo; first += chunk) {
        const std::size_t n = std::min(chunk, todo - first);
        // coefficients transposed, [tap][candidate], so neighbouring candidates read a tap together
        for (std::size_t c = 0; c < n; ++c) {
            const LpcCandidate& cand = unique[first + c];
            int64_t sum_abs = 0;
            for (int j = 0; j < cand.order; ++j) {
                qc[std::size_t(j) * n + c] = cand.qc[j];
                sum_abs += std::abs(int64_t{cand.qc[j]});
            }
            // finest partition order: 2^p must divide the block, and no partition may be shorter than the order
            int max_p = 0;
            for (int p = 1; p <= 8; ++p) {
                if (bsize % (1u << p) != 0 || (bsize >> p) < uint32_t(cand.order)) break;
                max_p = p;
            }
            info[c] = detail::CandidateInfo{.order = cand.order, .shift = cand.shift,
                                            .narrow = max_sum_abs_qc > 0 && sum_abs <= max_sum_abs_qc,
                                            .max_p = max_p};
        }
        const detail::Chunk work{.shifted = shifted, .bsize = bsize, .new_samples = first == 0, .qc = qc.data(),
                                 .info = info.data(), .count = n, .rice_out = unique_rice.data() + first};
        std::string error;
        if (!b->price(slot, work, seconds, error)) {
            gpu_failed(error);
            return false;
        }
    }
    static const bool timing = detail::environment("CHISEL_GPU_TIMING").has_value();
    if (timing) {
        Logger::log(LogLevel::Debug, "gpu batch bsize " + std::to_string(bsize) + " count " + std::to_string(todo) +
                    " ms " + std::to_string(seconds * 1000.0), "GPU");
    }
    for (std::size_t i = 0; i < count; ++i) rice_out[i] = unique_rice[unique_of[i]];
    return true;
}

void set_zopfli_enabled(const bool on) {
    zopfli_on.store(on && available());
}

bool zopfli_enabled() {
    return zopfli_on.load(std::memory_order_relaxed);
}

int zopfli_fill_cache(void*, const unsigned char* in, const std::size_t instart, const std::size_t inend,
                      unsigned short* length, unsigned short* dist, unsigned char* sublen) {
    static_assert(ZOPFLI_CACHE_LENGTH == 16, "the kernels write 16 cache entries per position");
    detail::Backend* b = backend();
    if (b == nullptr || failed.load(std::memory_order_relaxed)) return 0;
    // on small blocks the GPU waits on its longest chain: zopfli searches them faster itself
    static const std::size_t min_block = [] {
        const auto text = detail::environment("CHISEL_GPU_ZOPFLI_MIN");
        return text ? static_cast<std::size_t>(std::strtoull(text->c_str(), nullptr, 10)) : std::size_t{131072};
    }();
    if (inend <= instart || inend - instart < std::max<std::size_t>(min_block, ZOPFLI_MAX_MATCH)) return 0;
    // indices relative to the first byte the hash covers
    const std::size_t base = instart > ZOPFLI_WINDOW_SIZE ? instart - ZOPFLI_WINDOW_SIZE : 0;
    const std::size_t bytes = inend - base;
    if (bytes > (std::size_t{1} << 30)) return 0;
    if (!prepared(b)) return 0;
    static const bool try_only = detail::environment("CHISEL_GPU_ZOPFLI_TRY").has_value();
    const int slot = try_only ? take_slot() : wait_for_slot();
    if (slot < 0) return 0;
    const SlotRelease release{slot};
    if (failed.load(std::memory_order_relaxed)) return 0;

    // the hash as zopfli builds it from base to inend, kept for every byte instead of a window
    std::vector<uint8_t> data(bytes + ZOPFLI_MAX_MATCH, 0);
    std::memcpy(data.data(), in + base, bytes);
    std::vector<uint16_t> same(bytes + ZOPFLI_MAX_MATCH), val2(bytes + ZOPFLI_MAX_MATCH);
    std::vector<uint16_t> prev1(bytes + ZOPFLI_MAX_MATCH), prev2(bytes + ZOPFLI_MAX_MATCH);
    {
        ZopfliHash hash;
        ZopfliAllocHash(ZOPFLI_WINDOW_SIZE, &hash);
        ZopfliResetHash(ZOPFLI_WINDOW_SIZE, &hash);
        ZopfliWarmupHash(in, base, inend, &hash);
        for (std::size_t i = base; i < inend; ++i) {
            ZopfliUpdateHash(in, i, inend, &hash);
            const auto hp = static_cast<unsigned short>(i & ZOPFLI_WINDOW_MASK);
            const std::size_t at = i - base;
            same[at] = hash.same[hp];
            val2[at] = static_cast<uint16_t>(hash.hashval2[hp]);
            prev1[at] = hash.prev[hp] == hp ? 0 : static_cast<uint16_t>((hp - hash.prev[hp]) & ZOPFLI_WINDOW_MASK);
            prev2[at] = hash.prev2[hp] == hp ? 0 : static_cast<uint16_t>((hp - hash.prev2[hp]) & ZOPFLI_WINDOW_MASK);
        }
        ZopfliCleanHash(&hash);
    }

    // zopfli caches the positions a full 258-byte match fits after
    const auto rel_instart = static_cast<uint32_t>(instart - base);
    const auto rel_inend = static_cast<uint32_t>(inend - base);
    const uint32_t positions = rel_inend - ZOPFLI_MAX_MATCH + 1 - rel_instart;
    const uint32_t block = rel_inend - rel_instart;
    // a dispatch stays short: the system resets a GPU that holds the display back too long
    constexpr uint32_t kChunk = 1u << 17;
    double seconds = 0;
    ThreadPool* pool = ThreadPool::current();
    // the cache is written only once every chunk ran: until then zopfli could still take the block back
    std::vector<uint16_t> g_length(positions), g_dist(positions);
    std::vector<uint8_t> g_sublen(std::size_t{positions} * ZOPFLI_CACHE_LENGTH * 3);
    for (uint32_t done = 0; done < positions; done += kChunk) {
        if (pool != nullptr && pool->stop_requested()) return 0;
        const uint32_t count = std::min(kChunk, positions - done);
        const detail::ZopfliChunk chunk{.in = data.data(), .same = same.data(), .val2 = val2.data(),
                                        .prev1 = prev1.data(), .prev2 = prev2.data(), .bytes = bytes,
                                        .new_block = done == 0, .instart = rel_instart, .inend = rel_inend,
                                        .first = rel_instart + done, .count = count, .out_positions = positions};
        std::string error;
        if (!b->zopfli_walk(slot, chunk, done + count >= positions, g_length.data(), g_dist.data(), g_sublen.data(),
                            seconds, error)) {
            gpu_failed(error);
            return 0;
        }
    }

    if (verify_requested()) {
        std::vector<uint16_t> c_length, c_dist;
        std::vector<uint8_t> c_sublen;
        zopfli_cpu_fill(in, instart, inend, c_length, c_dist, c_sublen);
        for (uint32_t i = 0; i < positions; ++i) {
            if (c_length[i] != g_length[i] || c_dist[i] != g_dist[i] ||
                std::memcmp(&c_sublen[std::size_t{i} * 48], &g_sublen[std::size_t{i} * 48], 48) != 0) {
                Logger::log(LogLevel::Error, "GPU longest match differs from the CPU's at byte " +
                            std::to_string(instart + i) + " of a " + std::to_string(block) + "-byte block", "GPU");
                // the CPU's results go on, so the output stays right
                std::memcpy(g_length.data(), c_length.data(), std::size_t{positions} * sizeof(uint16_t));
                std::memcpy(g_dist.data(), c_dist.data(), std::size_t{positions} * sizeof(uint16_t));
                std::memcpy(g_sublen.data(), c_sublen.data(), std::size_t{positions} * ZOPFLI_CACHE_LENGTH * 3);
                break;
            }
        }
    }
    std::memcpy(length, g_length.data(), std::size_t{positions} * sizeof(uint16_t));
    std::memcpy(dist, g_dist.data(), std::size_t{positions} * sizeof(uint16_t));
    std::memcpy(sublen, g_sublen.data(), std::size_t{positions} * ZOPFLI_CACHE_LENGTH * 3);
    static const bool timing = detail::environment("CHISEL_GPU_TIMING").has_value();
    if (timing) {
        Logger::log(LogLevel::Debug, "gpu zopfli block " + std::to_string(block) + " positions " +
                    std::to_string(positions) + " ms " + std::to_string(seconds * 1000.0), "GPU");
    }
    return 1;
}

} // namespace chisel::gpu
