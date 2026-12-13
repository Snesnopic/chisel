//
// Created by Giuseppe Francione on 19/10/25.
//

/**
 * @file wavpack_processor.hpp
 * @brief Declares WavPackProcessor for WavPack audio recompression and cover extraction.
 */

#ifndef CHISEL_WAVPACK_PROCESSOR_HPP
#define CHISEL_WAVPACK_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Recompresses WavPack (.wv) audio losslessly at very-high xmode 6 and extracts APEv2 cover art.
     *
     * Decodes and re-encodes with libwavpack using CONFIG_VERY_HIGH_FLAG | CONFIG_EXTRA_MODE
     * (xmode 6), merging sibling .wvc correction files via OPEN_WVC, and copies APEv2 tags
     * and leading ID3v2 tags when preserve_metadata is true.
     * @see https://github.com/Snesnopic/chisel/wiki/WavPackProcessor
     */
    class WavPackProcessor final : public IProcessor {
    public:
        // --- self-description ---
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "WavpackProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 2> kMimes = { "audio/x-wavpack", "audio/x-wavpack-correction" };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 3> kExts = { ".wv", ".wvp", ".wvc" };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
            return FileCategory::Audio;
        }

        // --- capabilities ---
        [[nodiscard]] bool can_recompress() const noexcept override { return true; }
        [[nodiscard]] bool can_extract_contents() const noexcept override { return true; }

        // --- operations ---

        /**
         * @brief Re-encodes WavPack losslessly with CONFIG_VERY_HIGH_FLAG and xmode 6; passes standalone .wvc through.
         *
         * Decodes with OPEN_TAGS | OPEN_WVC (merging sibling .wvc correction files)
         * and re-encodes losslessly with CONFIG_VERY_HIGH_FLAG | CONFIG_EXTRA_MODE
         * (xmode 6), copying APEv2 tags and leading ID3v2 tags when preserving metadata.
         *
         * @param input Path to the source WavPack file (.wv).
         * @param output Path to write the optimized WavPack file.
         * @param options Processing options.
         * @throws std::runtime_error if the libwavpack encoder or decoder fails.
         */
        void recompress(const std::filesystem::path& input,
                        const std::filesystem::path& output, const ProcessingOptions &options) override;

        /**
         * @brief Extracts embedded cover art via AudioMetadataUtil into a temporary directory.
         * @param input_path Path to the source file.
         * @return ExtractedContent struct or nullopt if no cover art was found.
         */
        std::optional<ExtractedContent> prepare_extraction(
            const std::filesystem::path& input_path) override;

        /**
         * @brief Reinserts optimized cover art via AudioMetadataUtil while preserving foreign leading ID3v2 tags.
         * @param content The ExtractedContent struct.
         * @param options Processing options.
         * @return Path to the finalized file.
         */
        std::filesystem::path finalize_extraction(const ExtractedContent &content, const ProcessingOptions &options) override;

        // --- integrity check ---

        /**
         * @brief Compares decoded WavPack PCM samples and parameters, or raw bytes for standalone .wvc files.
         *
         * @param a First WavPack file.
         * @param b Second WavPack file.
         * @return true if the decoded PCM data and audio parameters are identical.
         */
        [[nodiscard]] bool raw_equal(const std::filesystem::path &a, const std::filesystem::path &b) const override;
    };

} // namespace chisel

#endif // CHISEL_WAVPACK_PROCESSOR_HPP