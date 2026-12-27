//
// Created by Giuseppe Francione on 19/10/25.
//

/**
 * @file mkv_processor.hpp
 * @brief Declares MkvProcessor for Matroska and WebM files.
 */

#ifndef CHISEL_MKV_PROCESSOR_HPP
#define CHISEL_MKV_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>
#include "random_utils.hpp"
#include "audio_metadata_util.hpp"
#include "file_type.hpp"
#include "file_utils.hpp"

namespace chisel {

    /**
     * @brief Rewrites MKV/MKA/WebM containers, recompresses their FLAC and MP3 tracks and extracts image attachments.
     * @see https://github.com/Snesnopic/chisel/wiki/MkvProcessor
     */
    class MkvProcessor final : public IProcessor {
    public:
        // --- self-description ---
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "MkvProcessor";
        }
        [[nodiscard]] std::string_view zopfli_format() const noexcept override { return "mkv"; }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 4> kMimes = {
                "video/x-matroska", "audio/x-matroska", "video/webm", "audio/webm"
            };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 3> kExts = { ".mkv", ".mka", ".webm" };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] constexpr FileCategory get_category(const std::string_view extension) const noexcept override {
            return extension == ".mka" ? FileCategory::Audio : FileCategory::Video;
        }

        // --- capabilities ---
        [[nodiscard]] bool can_recompress() const noexcept override { return true; }
        [[nodiscard]] bool can_extract_contents() const noexcept override { return true; }

        // --- operations ---

        /**
         * @brief Recompresses the audio tracks (MkvAudio) and writes the container again (MkvRewriter). What can't be read is left as is.
         * @param input Path to the source MKV/WebM file.
         * @param output Path to write the optimized file.
         * @param options Processing options.
         */
        void recompress(const std::filesystem::path& input,
                        const std::filesystem::path& output, const ProcessingOptions &options) override;

        /**
         * @brief Extracts embedded cover art and image attachments into a temp dir via AudioMetadataUtil.
         * @param input_path Path to the MKV file.
         * @return ExtractedContent struct or nullopt.
         */
        std::optional<ExtractedContent> prepare_extraction(
            const std::filesystem::path& input_path) override;

        /**
         * @brief Reinserts cover art via AudioMetadataUtil::rebuildCovers() and verifies tracks with raw_equal().
         * @param content The ExtractedContent struct.
         * @param options Processing options.
         * @return Path to the finalized MKV file.
         */
        std::filesystem::path finalize_extraction(const ExtractedContent &content, const ProcessingOptions &options) override;

        // --- integrity check ---

        /**
         * @brief Compares track codecs, private data, frames, and padding via compare_mkv_tracks().
         * @return False when the tracks differ or the first file can't be read, logging why.
         */
        [[nodiscard]] bool raw_equal(const std::filesystem::path& a, const std::filesystem::path& b) const override;
    };

} // namespace chisel

#endif // CHISEL_MKV_PROCESSOR_HPP