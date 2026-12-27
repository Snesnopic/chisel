//
// Created by Giuseppe Francione on 24/12/26.
//

/**
 * @file audio_frames.hpp
 * @brief Decodes the FLAC, MP3, ALAC and Vorbis frames a container holds, one at a time.
 */
#ifndef CHISEL_AUDIO_FRAMES_HPP
#define CHISEL_AUDIO_FRAMES_HPP

#include "mkv_elements.hpp"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

namespace chisel {

/**
 * @brief Keeps a digest of the audio every frame decodes to, its length and format included.
 */
class AudioFrames {
public:
    virtual ~AudioFrames() = default;

    /**
     * @brief Decodes the frame that starts at @p p.
     * @return How many of the @p n bytes it took, 0 when it doesn't decode.
     */
    virtual std::size_t decode(const std::uint8_t* p, std::size_t n) = 0;

    [[nodiscard]] const mkv::Digest& audio() const noexcept { return audio_; }

    /// @brief The samples of all the frames, however they divide them. Only FLAC has it.
    struct Stream {
        std::uint64_t samples = 0;
        std::vector<mkv::Digest> digests;  ///< the format and where it changes, then each channel
        bool operator==(const Stream&) const = default;
    };
    [[nodiscard]] const Stream& stream() const noexcept { return stream_; }

    /// @brief A decoder for a Matroska track, or null for the codecs that have none here.
    static std::unique_ptr<AudioFrames> for_track(std::string_view codec, const std::vector<std::uint8_t>& codec_private);

protected:
    mkv::Digest audio_;
    Stream stream_;
};

} // namespace chisel

#endif // CHISEL_AUDIO_FRAMES_HPP
