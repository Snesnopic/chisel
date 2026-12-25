//
// Created by Giuseppe Francione on 24/12/26.
//

/**
 * @file video_config.hpp
 * @brief vidclean's and cavlc2cabac's settings, and their passes over a file.
 */
#ifndef CHISEL_VIDEO_CONFIG_HPP
#define CHISEL_VIDEO_CONFIG_HPP

#include "../../include/logger.hpp"
#include "../../include/thread_pool.hpp"
#include "lossless_steps.hpp"
#include <cavlc2cabac.hpp>
#include <vidclean.hpp>
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>

namespace chisel {

template <class Config>
Config video_config(const std::string_view tag) {
    Config cfg;
    // both would otherwise start a thread per core for every file, whatever --threads says
    cfg.max_threads = 1;
    if (ThreadPool* pool = ThreadPool::current()) {
        cfg.parallel_for = [pool](const std::size_t n, const std::function<void(std::size_t)>& body) {
            pool->parallel_for(n, body);
        };
    }
    // a file they can't handle stays as it is, which is no reason for a warning
    cfg.on_message = [tag = std::string(tag)](const auto, const std::string_view text) {
        Logger::log(LogLevel::Debug, std::string(text), tag);
    };
    return cfg;
}

/**
 * @brief Takes out filler, repeated parameter sets, delimiters, unused gaps and null packets.
 * @param may_defragment Tells whether a fragmented MP4 may become an ordinary one.
 */
inline LosslessStep video_clean_step(const std::string_view tag, const std::function<bool(const std::filesystem::path&)>& may_defragment) {
    return {.run = [tag, may_defragment](const std::filesystem::path& input, const std::filesystem::path& output) {
                auto cfg = video_config<vidclean::Config>(tag);
                cfg.defragment_mp4 = may_defragment(input);
                vidclean::Stats stats;
                if (!vidclean::clean_file(input, output, cfg, &stats) || stats.status != vidclean::Status::ok) return false;
                Logger::log(LogLevel::Info, "Video framing: " + std::to_string(stats.input_bytes) + " -> " + std::to_string(stats.output_bytes) +
                            " bytes: " + input.string(), tag);
                return true;
            },
            .same = [tag](const std::filesystem::path& a, const std::filesystem::path& b) {
                return vidclean::verify_equal(a, b, video_config<vidclean::Config>(tag).on_message);
            }};
}

/// @brief Codes the symbols of H.264 CAVLC slices with CABAC.
inline LosslessStep video_cabac_step(const std::string_view tag) {
    return {.run = [tag](const std::filesystem::path& input, const std::filesystem::path& output) {
                auto cfg = video_config<cavlc2cabac::Config>(tag);
                cfg.strip_mp4_padding = false;
                cavlc2cabac::Stats stats;
                if (!cavlc2cabac::convert_file(input, output, cfg, &stats) || !stats.modified) return false;
                Logger::log(LogLevel::Info, "H.264 CAVLC to CABAC: " + std::to_string(stats.input_bytes) + " -> " + std::to_string(stats.output_bytes) +
                            " bytes: " + input.string(), tag);
                return true;
            },
            .same = [tag](const std::filesystem::path& a, const std::filesystem::path& b) {
                return cavlc2cabac::verify_equal(a, b, video_config<cavlc2cabac::Config>(tag).on_message);
            }};
}

} // namespace chisel

#endif // CHISEL_VIDEO_CONFIG_HPP
