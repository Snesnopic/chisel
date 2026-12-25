//
// Created by Giuseppe Francione on 24/12/26.
//

#include "../../include/video_processor.hpp"
#include "../utils/video_config.hpp"

/**
 * @file video_processor.cpp
 * @brief Hands transport streams and raw video streams to vidclean, and raw H.264 to cavlc2cabac.
 */

namespace chisel {

namespace fs = std::filesystem;

namespace {

std::vector<LosslessStep> steps(const std::string_view tag) {
    return {video_clean_step(tag, [](const fs::path&) { return false; }), video_cabac_step(tag)};
}

} // namespace

void VideoProcessor::recompress(const fs::path& input_path, const fs::path& output_path, const ProcessingOptions&) {
    run_steps(steps(get_name()), input_path, output_path);
}

bool VideoProcessor::raw_equal(const fs::path& a, const fs::path& b) const {
    return same_bytes(a, b) || same_after_steps(steps(get_name()), a, b, get_name());
}

} // namespace chisel
