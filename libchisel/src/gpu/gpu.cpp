//
// Created by Giuseppe Francione on 03/12/26.
//

#include "../../include/gpu.hpp"
#include "../../include/logger.hpp"
#include "gpu_backend.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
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
    // the GPU works next to the CPU threads: a thread finding every slot taken prices its subframe on the CPU
    int slot = -1;
    for (int s = 0; s < detail::kSlots && slot < 0; ++s) {
        bool expected = false;
        if (slot_busy[s].compare_exchange_strong(expected, true)) slot = s;
    }
    if (slot < 0) return false;
    struct Release {
        int slot;
        ~Release() { slot_busy[slot].store(false); }
    } release{slot};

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
            if (!failed.exchange(true)) {
                Logger::log(LogLevel::Warning, "GPU work failed, the rest runs on the CPU: " + error, "GPU");
            }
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

} // namespace chisel::gpu
