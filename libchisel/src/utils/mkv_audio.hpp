//
// Created by Giuseppe Francione on 24/12/26.
//

/**
 * @file mkv_audio.hpp
 * @brief Recompresses the FLAC, ALAC, AAC, MP3 and Vorbis tracks of a Matroska file while it's read.
 */
#ifndef CHISEL_MKV_AUDIO_HPP
#define CHISEL_MKV_AUDIO_HPP

#include "../../include/mkv_writer.hpp"
#include "../../include/options.hpp"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string_view>
#include <vector>

namespace chisel {

/**
 * @brief Takes a track's frames in order and gives back as many, each playing the same samples in fewer bytes.
 *
 * @details FLAC tracks are encoded a few minutes at a time, with the block size they have. A track that can't
 * be handled, or doesn't get smaller, stays as it is.
 */
class MkvAudio {
public:
    MkvAudio(std::filesystem::path input, const ProcessingOptions& options, std::string_view tag);
    ~MkvAudio();
    MkvAudio(const MkvAudio&) = delete;
    MkvAudio& operator=(const MkvAudio&) = delete;

    [[nodiscard]] static bool wants(const MkvTrackInfo& track);

    void add(const MkvTrackInfo& track, const std::uint8_t* frame, std::size_t size);

    /// @brief The tracks that got smaller. Their files last as long as this object.
    std::vector<MkvTrackFrames> finish();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace chisel

#endif // CHISEL_MKV_AUDIO_HPP
