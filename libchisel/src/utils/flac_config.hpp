//
// Created by Giuseppe Francione on 24/12/26.
//

/**
 * @file flac_config.hpp
 * @brief flacoutcpp's settings for chisel's options and thread pool.
 */
#ifndef CHISEL_FLAC_CONFIG_HPP
#define CHISEL_FLAC_CONFIG_HPP

#include "../../include/options.hpp"
#include "../../include/thread_pool.hpp"
#include <flacoutcpp.hpp>
#include <cstddef>
#include <functional>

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
    return cfg;
}

} // namespace chisel

#endif // CHISEL_FLAC_CONFIG_HPP
