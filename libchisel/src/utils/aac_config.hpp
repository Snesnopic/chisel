//
// Created by Giuseppe Francione on 24/12/26.
//

/**
 * @file aac_config.hpp
 * @brief aacpacker's settings, shared by every processor that repacks AAC.
 */
#ifndef CHISEL_AAC_CONFIG_HPP
#define CHISEL_AAC_CONFIG_HPP

#include "../../include/logger.hpp"
#include "../../include/thread_pool.hpp"
#include <aacpacker.hpp>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace chisel {

inline aacpacker::Config aac_config(const std::string_view tag) {
    aacpacker::Config cfg;
    // aacpacker would otherwise start a thread per core for every file, whatever --threads says
    cfg.max_threads = 1;
    if (ThreadPool* pool = ThreadPool::current()) {
        cfg.parallel_for = [pool](const std::size_t n, const std::function<void(std::size_t)>& body) {
            pool->parallel_for(n, body);
        };
    }
    cfg.on_message = [tag = std::string(tag)](const aacpacker::MessageLevel level, const std::string_view text) {
        Logger::log(level == aacpacker::MessageLevel::error ? LogLevel::Warning : LogLevel::Debug, std::string(text), tag);
    };
    // aacpacker takes every fill element out, those holding an encoder's name too: some decoders look for it
    cfg.strip_fil_padding = false;
    // the containers are cleaned by chisel
    cfg.strip_mp4_padding = false;
    return cfg;
}

/**
 * @brief The sampling frequency index of the frames an AudioSpecificConfig describes.
 * @return Nothing unless they're AAC LC of 1024 samples, with SBR or PS on top or not.
 */
inline std::optional<int> aac_rate_index(const std::vector<std::uint8_t>& config) {
    std::size_t at = 0;
    bool cut_off = false;
    const auto bits = [&](const unsigned n) {
        unsigned v = 0;
        for (unsigned i = 0; i < n; ++i, ++at) {
            cut_off = cut_off || at / 8 >= config.size();
            v = v << 1 | (cut_off ? 0u : config[at / 8] >> (7 - at % 8) & 1u);
        }
        return v;
    };
    const auto object_type = [&] {
        const unsigned type = bits(5);
        return type == 31 ? 32 + bits(6) : type;
    };
    unsigned type = object_type();
    const unsigned rate = bits(4);
    bits(4);
    if (type == 5 || type == 29) {
        // sbr and ps say their own rate, then what they sit on
        if (bits(4) == 15) bits(24);
        type = object_type();
    }
    const bool short_frames = bits(1) != 0;
    const bool on_core = bits(1) != 0;
    if (cut_off || type != 2 || rate > 12 || short_frames || on_core) return std::nullopt;
    return static_cast<int>(rate);
}

} // namespace chisel

#endif // CHISEL_AAC_CONFIG_HPP
