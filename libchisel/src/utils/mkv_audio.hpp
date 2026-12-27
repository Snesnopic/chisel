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
 * @brief Takes a track's frames in order and gives back others that play the same samples in fewer bytes.
 *
 * @details There are as many, each with the samples of its own, but for FLAC tracks without gaps, whose audio is divided
 * into the blocks that take the fewest bytes. FLAC tracks are encoded a few minutes at a time.
 * A track that can't be handled, or doesn't get smaller, stays as it is.
 */
class MkvAudio {
public:
    /// @param undividable The FLAC tracks that keep their block size.
    MkvAudio(std::filesystem::path input, const ProcessingOptions& options, std::string_view tag, std::set<std::uint64_t> undividable = {});
    ~MkvAudio();
    MkvAudio(const MkvAudio&) = delete;
    MkvAudio& operator=(const MkvAudio&) = delete;

    [[nodiscard]] static bool wants(const MkvTrackInfo& track);

    void add(const MkvTrackInfo& track, const MkvFrame& frame);

    /// @brief The tracks that got smaller. Their files last as long as this object.
    std::vector<MkvTrackFrames> finish();

    /// @brief The FLAC tracks that turned out to need their own blocks: only another pass can encode them.
    [[nodiscard]] const std::set<std::uint64_t>& undividable() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace chisel

#endif // CHISEL_MKV_AUDIO_HPP
