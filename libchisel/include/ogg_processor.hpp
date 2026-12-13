//
// Created by Giuseppe Francione on 18/11/25.
//

/**
 * @file ogg_processor.hpp
 * @brief Declares OggProcessor for Ogg audio and video containers.
 */

#ifndef CHISEL_OGG_PROCESSOR_HPP
#define CHISEL_OGG_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Recompresses Ogg Theora, Vorbis, and FLAC streams, strips Opus comments, and extracts cover art.
     * @details Uses rehuff_theora, OptiVorbis, libFLAC level 8, and AudioMetadataUtil; skips chained streams.
     * @see https://github.com/Snesnopic/chisel/wiki/OggProcessor
     */
    class OggProcessor final : public IProcessor {
    public:
        // self-description
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "OggProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            // video/ogg is listed for completeness; qadmimes maps every "OggS"
            // file to audio/ogg today, video included, so that is the mime this
            // processor actually receives .ogv files under
            static constexpr std::array<std::string_view, 5> kMimes = {
                "audio/ogg", "audio/vorbis", "audio/opus", "audio/oga", "video/ogg"
            };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 5> kExts = {
                ".ogg", ".opus", ".oga", ".ogv", ".ogx"
            };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] constexpr FileCategory get_category(const std::string_view extension) const noexcept override {
            return extension == ".ogv" || extension == ".ogx" ? FileCategory::Video : FileCategory::Audio;
        }

        // capabilities
        [[nodiscard]] bool can_recompress() const noexcept override { return true; }
        [[nodiscard]] bool can_extract_contents() const noexcept override { return true; }

        // operations

        /**
         * @brief Re-encodes Theora (rehuff_theora), Vorbis (OptiVorbis), Ogg-FLAC (libFLAC 8/LPC16); strips Opus tags.
         * @param input Path to the source Ogg file.
         * @param output Path to write the optimized file.
         * @param options Processing options.
         */
        void recompress(const std::filesystem::path& input,
                        const std::filesystem::path& output, const ProcessingOptions &options) override;

        /**
         * @brief Extracts embedded cover art into a temp dir via AudioMetadataUtil::prepareCoverExtraction().
         * @param input_path Path to the Ogg file.
         * @return ExtractedContent struct or nullopt.
         */
        std::optional<ExtractedContent> prepare_extraction(
            const std::filesystem::path& input_path) override;

        /**
         * @brief Reinserts optimized cover art via AudioMetadataUtil::finalizeCoverExtraction().
         * @param content The ExtractedContent struct.
         * @param options Processing options (unused here).
         * @return Path to the finalized Ogg file.
         */
        std::filesystem::path finalize_extraction(const ExtractedContent &content, const ProcessingOptions &options) override;

        // integrity check

        /**
         * @brief Compares Ogg-FLAC PCM, Theora digests + side hashes, Opus packets/granules, or trusts single Vorbis.
         * @param a First Ogg file.
         * @param b Second Ogg file.
         * @return true if audio/video streams match under the codec-specific check.
         */
        [[nodiscard]] bool raw_equal(const std::filesystem::path &a, const std::filesystem::path &b) const override;
    };

} // namespace chisel

#endif // CHISEL_OGG_PROCESSOR_HPP