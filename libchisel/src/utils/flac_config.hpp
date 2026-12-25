//
// Created by Giuseppe Francione on 24/12/26.
//

/**
 * @file flac_config.hpp
 * @brief flacoutcpp's settings for chisel's options, thread pool and GPU.
 */
#ifndef CHISEL_FLAC_CONFIG_HPP
#define CHISEL_FLAC_CONFIG_HPP

#include "../../include/gpu.hpp"
#include "../../include/logger.hpp"
#include "../../include/options.hpp"
#include "../../include/thread_pool.hpp"
#include <flacoutcpp.hpp>
#include <optimizer.hpp>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

static_assert(sizeof(flacoutcpp::PricingCandidate) == sizeof(chisel::gpu::LpcCandidate) &&
              offsetof(flacoutcpp::PricingCandidate, order) == offsetof(chisel::gpu::LpcCandidate, order) &&
              offsetof(flacoutcpp::PricingCandidate, shift) == offsetof(chisel::gpu::LpcCandidate, shift),
              "the GPU reads flacoutcpp's candidates as they are");

namespace chisel {

inline flacoutcpp::Config flac_config(const ProcessingOptions& options) {
    flacoutcpp::Config cfg;
    cfg.verbose = false;
    if (options.flac_exhaustive) {
        // what flacout's own -e means given alone: exact pricing, the full predictor sweep, its own window set
        cfg.exhaustive = true;
        cfg.max_candidates = 0;
        cfg.precision_rungs = 0;
        cfg.adaptive_windows = false;
    }
    // flacoutcpp would otherwise start a thread per core for every file, whatever --threads says
    cfg.max_threads = 1;
    if (ThreadPool* pool = ThreadPool::current()) {
        cfg.max_threads = static_cast<unsigned>(pool->size());
        cfg.parallel_for = [pool](const std::size_t n, const std::function<void(std::size_t)>& body) {
            pool->parallel_for(n, body);
        };
    }
    if (options.use_gpu && gpu::available()) {
        cfg.batch_pricer = [](const int32_t* shifted, const uint32_t bsize, const int64_t bound,
                              const flacoutcpp::PricingCandidate* candidates, const std::size_t count,
                              uint32_t* rice_out) {
            const auto* gpu_candidates = reinterpret_cast<const gpu::LpcCandidate*>(candidates);
            if (!gpu::price_lpc(shifted, bsize, bound, gpu_candidates, count, rice_out)) return false;
            // development check: every GPU cost against flacoutcpp's own
            if (gpu::verify_requested()) {
                std::vector<uint32_t> cpu(count);
                flacoutcpp::Optimizer::price_candidates(shifted, bsize, bound, candidates, count, cpu.data());
                std::size_t wrong = 0;
                for (std::size_t i = 0; i < count; ++i) wrong += cpu[i] != rice_out[i];
                if (wrong != 0) {
                    Logger::log(LogLevel::Error, "GPU priced " + std::to_string(wrong) + " of " +
                                std::to_string(count) + " candidates differently (block of " +
                                std::to_string(bsize) + ")", "flac");
                    std::copy(cpu.begin(), cpu.end(), rice_out);
                }
            }
            return true;
        };
    }
    return cfg;
}

} // namespace chisel

#endif // CHISEL_FLAC_CONFIG_HPP
