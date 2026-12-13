//
// Created by Giuseppe Francione on 10/08/26.
//

/**
 * @file flacout_processor.hpp
 * @brief FLAC audio processor using flacoutcpp and AudioMetadataUtil.
 */

#ifndef CHISEL_FLACOUT_PROCESSOR_HPP
#define CHISEL_FLACOUT_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

/**
 * @brief Recompresses FLAC audio with flacoutcpp and extracts embedded cover art for image optimization.
 * @see https://github.com/Snesnopic/chisel/wiki/FlacoutProcessor
 */
class FlacoutProcessor final : public IProcessor {
public:
    // --- self-description ---
    [[nodiscard]] std::string_view get_name() const noexcept override {
        return "FlacoutProcessor";
    }

    [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
        static constexpr std::array<std::string_view, 2> kMimes = { "audio/flac", "audio/x-flac" };
        return {kMimes.data(), kMimes.size()};
    }

    [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
        static constexpr std::array<std::string_view, 1> kExts = { ".flac" };
        return {kExts.data(), kExts.size()};
    }

    [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
    return FileCategory::Audio;
    }

    // --- capabilities ---
    [[nodiscard]] bool can_recompress() const noexcept override { return true; }

    /**
     * @brief Reports that embedded cover art can be extracted via AudioMetadataUtil.
     * @return true
     */
    [[nodiscard]] bool can_extract_contents() const noexcept override { return true; }

    /**
     * @brief Extracts embedded cover art from a FLAC file via AudioMetadataUtil.
     * @param input_path Path to the source file.
     * @return ExtractedContent with cover art files, or std::nullopt.
     */
    std::optional<ExtractedContent> prepare_extraction(
        const std::filesystem::path& input_path) override;

    /**
     * @brief Reinserts optimized cover art into the FLAC file via AudioMetadataUtil.
     * @param content Content descriptor from prepare_extraction.
     * @param options Processing options (unused).
     * @return Path to the finalized file.
     */
    std::filesystem::path finalize_extraction(const ExtractedContent &content, const ProcessingOptions &options) override;

    /**
     * @brief Recompresses a FLAC file with flacoutcpp, using exhaustive search if flac_exhaustive is set.
     * @param input Path to the source FLAC file.
     * @param output Path to write the optimized FLAC file.
     * @param options Processing options (preserve_metadata, flac_exhaustive).
     * @throws std::runtime_error if flacoutcpp fails on an undamaged input.
     */
    void recompress(const std::filesystem::path &input, const std::filesystem::path &output, const ProcessingOptions &options) override;

    // --- integrity check ---

    /**
     * @brief Decodes both FLAC files to PCM with libFLAC (stripping leading ID3v2 tags) and compares audio.
     * @param a First FLAC file.
     * @param b Second FLAC file.
     * @return true if the decoded PCM data and audio parameters are identical.
     */
    [[nodiscard]] bool raw_equal(const std::filesystem::path &a, const std::filesystem::path &b) const override;
};

} // namespace chisel

#endif //CHISEL_FLACOUT_PROCESSOR_HPP
