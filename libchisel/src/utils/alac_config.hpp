//
// Created by Giuseppe Francione on 24/12/26.
//

/**
 * @file alac_config.hpp
 * @brief alacout's settings, shared by every processor that recompresses ALAC.
 */
#ifndef CHISEL_ALAC_CONFIG_HPP
#define CHISEL_ALAC_CONFIG_HPP

#include "../../include/logger.hpp"
#include "../../include/thread_pool.hpp"
#include <alacout.hpp>
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>

namespace chisel {

inline alacout::Config alac_config(const std::string_view tag) {
    alacout::Config cfg;
    cfg.effort = 4;
    // alacout would otherwise start a thread per core for every file, whatever --threads says
    cfg.max_threads = 1;
    if (ThreadPool* pool = ThreadPool::current()) {
        cfg.parallel_for = [pool](const std::size_t n, const std::function<void(std::size_t)>& body) {
            pool->parallel_for(n, body);
        };
    }
    cfg.on_message = [tag = std::string(tag)](const alacout::MessageLevel level, const std::string_view text) {
        Logger::log(level == alacout::MessageLevel::error ? LogLevel::Warning : LogLevel::Debug, std::string(text), tag);
    };
    return cfg;
}

} // namespace chisel

#endif // CHISEL_ALAC_CONFIG_HPP
