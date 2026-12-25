//
// Created by Giuseppe Francione on 24/12/26.
//

#include "../../include/video_processor.hpp"
#include "../utils/video_config.hpp"

/**
 * @file video_processor.cpp
 * @brief Hands transport streams and raw video streams to vidclean.
 */

namespace chisel {

namespace fs = std::filesystem;

void VideoProcessor::recompress(const fs::path& input_path, const fs::path& output_path, const ProcessingOptions&) {
    run_steps({video_clean_step(get_name(), [](const fs::path&) { return false; })}, input_path, output_path);
}

bool VideoProcessor::raw_equal(const fs::path& a, const fs::path& b) const {
    return same_bytes(a, b) || vidclean::verify_equal(a, b, video_config<vidclean::Config>(get_name()).on_message);
}

} // namespace chisel
