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
#include <set>
#include <string_view>
#include <vector>

namespace chisel {

/**
 * @brief Takes a track's frames in order and gives back as many, each playing the same samples in fewer bytes.
 *
 * @details FLAC tracks are encoded a few minutes at a time, with the block size they have or, when it's small and the
 * track has no gaps, a multiple of it: ffmpeg gives FLAC the 40 samples of a TrueHD frame or the 512 of a DTS one.
 * A track that can't be handled, or doesn't get smaller, stays as it is.
 */
class MkvAudio {
public:
    /// @param unjoinable The FLAC tracks that keep their block size.
    MkvAudio(std::filesystem::path input, const ProcessingOptions& options, std::string_view tag, std::set<std::uint64_t> unjoinable = {});
    ~MkvAudio();
    MkvAudio(const MkvAudio&) = delete;
    MkvAudio& operator=(const MkvAudio&) = delete;

    [[nodiscard]] static bool wants(const MkvTrackInfo& track);

    void add(const MkvTrackInfo& track, const MkvFrame& frame);

    /// @brief The tracks that got smaller. Their files last as long as this object.
    std::vector<MkvTrackFrames> finish();

    /// @brief The FLAC tracks whose blocks turned out not to join: only another pass can encode them.
    [[nodiscard]] const std::set<std::uint64_t>& unjoinable() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace chisel

#endif // CHISEL_MKV_AUDIO_HPP
