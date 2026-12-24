//
// Created by Giuseppe Francione on 24/12/26.
//

/**
 * @file mkv_writer.hpp
 * @brief Rewrites a Matroska or WebM file in as few bytes as its contents allow.
 */
#ifndef CHISEL_MKV_WRITER_HPP
#define CHISEL_MKV_WRITER_HPP

#include "options.hpp"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace chisel {

/// @brief A track as its file declares it.
struct MkvTrackInfo {
    std::uint64_t number = 0;
    std::uint64_t uid = 0;
    std::string codec;
    std::vector<std::uint8_t> codec_private;
};

/// @brief New frames for a track whose audio was compressed again: they follow each other in a file.
struct MkvTrackFrames {
    std::uint64_t number = 0;                ///< the track's number
    std::vector<std::uint8_t> codec_private;
    std::filesystem::path file;
    std::vector<std::uint32_t> sizes;
};

/**
 * @brief Writes a Matroska file again: same tracks, frames, timestamps, tags and index, fewer bytes around them.
 *
 * @details Drops padding, checksums and values equal to their defaults, writes every size and number in its
 * shortest form, removes the bytes all the frames of a track start with (header removal), compresses zlib
 * tracks with Zopfli and bitmap subtitles nobody compressed. Blocks keep their order, cluster, lacing and kind.
 * WebM allows no track encodings, so its frames stay as they are.
 */
class MkvRewriter {
public:
    using Select = std::function<bool(const MkvTrackInfo&)>;
    using FrameSink = std::function<void(const MkvTrackInfo&, const std::uint8_t*, std::size_t)>;

    explicit MkvRewriter(std::filesystem::path input);
    ~MkvRewriter();
    MkvRewriter(const MkvRewriter&) = delete;
    MkvRewriter& operator=(const MkvRewriter&) = delete;

    /**
     * @brief Reads the whole file, handing the frames of the tracks @p select picks to @p sink in order.
     * @return False when it's damaged or holds something the writer doesn't handle: problem() says what.
     */
    bool scan(const Select& select = {}, const FrameSink& sink = {});

    /// @brief Gives a track new frames, one for each it has. Call it between scan() and write().
    void replace_track(MkvTrackFrames frames);

    /**
     * @brief Gives an attachment new data, once scan() has read it.
     * @return False when no attachment, or more than one, has this uid, name and type.
     */
    bool replace_attachment(std::uint64_t uid, const std::string& name, const std::string& media_type, std::vector<std::uint8_t> data);

    /**
     * @brief Writes the file. Throws std::runtime_error when the output can't be written, Interrupted on a stop.
     * @param options Null leaves the compression of subtitles as it is.
     */
    bool write(const std::filesystem::path& output, const ProcessingOptions* options);

    [[nodiscard]] const std::string& problem() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace chisel

#endif // CHISEL_MKV_WRITER_HPP
