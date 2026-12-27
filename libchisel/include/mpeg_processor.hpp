//
// Created by Giuseppe Francione on 18/11/25.
//

/**
 * @file mpeg_processor.hpp
 * @brief Declares MpegProcessor for MPEG Audio (MP3) files.
 */

#ifndef CHISEL_MPEG_PROCESSOR_HPP
#define CHISEL_MPEG_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Repacks MP3 Layer III frames with mp3packercpp and extracts cover art via AudioMetadataUtil.
     * @details Leaves Layer I/II and truncated last-frame files untouched; strips text tags if !preserve_metadata.
     * @see https://github.com/Snesnopic/chisel/wiki/MpegProcessor
     */
    class MpegProcessor final : public IProcessor {
    public:
        // --- self-description ---
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "MpegProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 1> kMimes = { "audio/mpeg" };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 1> kExts = { ".mp3" };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
            return FileCategory::Audio;
        }

        // --- capabilities ---
        /**
         * @brief Returns true; recompresses MP3 Layer III frames with mp3packercpp.
         * @return true
         */
        [[nodiscard]] bool can_recompress() const noexcept override {
            return true;
        }

        /**
         * @brief Returns true; extracts embedded cover art via AudioMetadataUtil.
         * @return true
         */
        [[nodiscard]] bool can_extract_contents() const noexcept override { return true; }

        // --- operations ---

        /**
         * @brief Repacks Layer III via mp3packercpp (recompress_huffman, keep_crc, preserve_xing); skips Layer I/II.
         * @throws std::runtime_error On compression failure or IO error.
         */
        void recompress(const std::filesystem::path& input,
                        const std::filesystem::path& output, const ProcessingOptions &options) override;

        /**
         * @brief Repacks a sound whose frames all have one bitrate into frames of one bitrate again, for players that need it.
         * @return False when they don't, when some are damaged or when the result sounds different: output is then to be ignored.
         */
        [[nodiscard]] bool repack_constant(const std::filesystem::path& input, const std::filesystem::path& output) const;

        /**
         * @brief Extracts embedded cover art into a temp dir via AudioMetadataUtil::extractCovers().
         * @param input_path Path to the MP3 file.
         * @return ExtractedContent struct with cover art files, or nullopt.
         */
        std::optional<ExtractedContent> prepare_extraction(
            const std::filesystem::path& input_path) override;

        /**
         * @brief Copies the MP3 and reinserts optimized cover art via AudioMetadataUtil::rebuildCovers().
         * @param content Content descriptor from prepare_extraction.
         * @param options Processing options (unused here).
         * @return Path to the finalized MP3 file.
         */
        std::filesystem::path finalize_extraction(const ExtractedContent &content, const ProcessingOptions &options) override;

        // --- integrity check ---

        /**
         * @brief Decodes both files with mp3packer::decode_pcm() and compares channels, sample rate, and samples.
         * @param a First MP3 file.
         * @param b Second MP3 file.
         * @return true if the decoded PCM data and audio parameters are identical.
         */
        [[nodiscard]] bool raw_equal(const std::filesystem::path &a, const std::filesystem::path &b) const override;

        /**
         * @brief True when the file carries a C2PA manifest (ID3 GEOB frame).
         */
        [[nodiscard]] bool is_signed(const std::filesystem::path& file_path) const override;
    };

} // namespace chisel

#endif // CHISEL_MPEG_PROCESSOR_HPP