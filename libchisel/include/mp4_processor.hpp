//
// Created by Giuseppe Francione on 25/08/26.
//

/**
 * @file mp4_processor.hpp
 * @brief Declares Mp4Processor for MP4, QuickTime, and 3GP ISOBMFF containers.
 */

#ifndef CHISEL_MP4_PROCESSOR_HPP
#define CHISEL_MP4_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

/**
 * @brief Cleans H.264, HEVC and AV1 framing, recodes CAVLC video with CABAC, recompresses AAC, ALAC, MP3 and FLAC tracks, strips padding and optional metadata boxes, and extracts cover art.
 * @see https://github.com/Snesnopic/chisel/wiki/Mp4Processor
 */
class Mp4Processor final : public IProcessor {
public:
    // --- self-description ---
    [[nodiscard]] std::string_view get_name() const noexcept override {
        return "Mp4Processor";
    }

    [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
        static constexpr std::array<std::string_view, 7> kMimes = {
            "audio/mp4", "audio/x-m4a", "video/mp4", "video/x-m4v", "video/quicktime", "video/3gpp", "video/3gpp2"
        };
        return {kMimes.data(), kMimes.size()};
    }

    [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
        static constexpr std::array<std::string_view, 8> kExts = {
            ".mp4", ".m4a", ".m4b", ".m4v", ".mov", ".qt", ".3gp", ".3g2"
        };
        return {kExts.data(), kExts.size()};
    }

    [[nodiscard]] constexpr FileCategory get_category(const std::string_view extension) const noexcept override {
        return extension == ".m4a" || extension == ".m4b" ? FileCategory::Audio : FileCategory::Video;
    }

    // --- capabilities ---
    [[nodiscard]] bool can_recompress() const noexcept override { return true; }

    /**
     * @brief Returns true; extracts embedded cover art via AudioMetadataUtil.
     * @return true
     */
    [[nodiscard]] bool can_extract_contents() const noexcept override { return true; }

    // --- operations ---

    /**
     * @brief Runs the video, container and audio tools in turn; fragmented files are only cleaned when nothing marks them as made for streaming.
     * @param input Path to the source file.
     * @param output Path to write the smaller file.
     * @param options Processing options.
     * @throws std::runtime_error when a file can't be read or written.
     */
    void recompress(const std::filesystem::path& input,
                    const std::filesystem::path& output, const ProcessingOptions &options) override;

    /**
     * @brief Extracts embedded cover art into a temp dir via AudioMetadataUtil::prepareCoverExtraction().
     * @param input_path Path to the source file.
     * @return ExtractedContent with cover art files, or std::nullopt.
     */
    std::optional<ExtractedContent> prepare_extraction(
        const std::filesystem::path& input_path) override;

    /**
     * @brief Reinserts optimized cover art via AudioMetadataUtil::finalizeCoverExtraction().
     * @param content Content descriptor from prepare_extraction.
     * @param options Processing options.
     * @return Path to the finalized file.
     */
    std::filesystem::path finalize_extraction(const ExtractedContent &content, const ProcessingOptions &options) override;

    // --- integrity check ---

    /**
     * @brief Compares the media data byte for byte; when it differs, takes the first file through the same tools again, checking each pass with its own verifier.
     * @param a First file.
     * @param b Second file.
     * @return true if nothing else changed.
     */
    [[nodiscard]] bool raw_equal(const std::filesystem::path &a, const std::filesystem::path &b) const override;

    /**
     * @brief True when the file carries a C2PA manifest (top-level uuid box).
     */
    [[nodiscard]] bool is_signed(const std::filesystem::path& file_path) const override;
};

} // namespace chisel

#endif //CHISEL_MP4_PROCESSOR_HPP
