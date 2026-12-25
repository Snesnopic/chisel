//
// Created by Giuseppe Francione on 24/12/26.
//

/**
 * @file mp4_audio.hpp
 * @brief Recompresses the MP3 and FLAC tracks of an MP4 or QuickTime file.
 */
#ifndef CHISEL_MP4_AUDIO_HPP
#define CHISEL_MP4_AUDIO_HPP

#include "../../include/options.hpp"
#include "lossless_steps.hpp"
#include <string_view>

namespace chisel {

/// @brief AAC and ALAC tracks have tools of their own, which read the file themselves.
LosslessStep mp4_audio_step(const ProcessingOptions& options, std::string_view tag);

} // namespace chisel

#endif // CHISEL_MP4_AUDIO_HPP
