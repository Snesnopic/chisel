//
// Created by Giuseppe Francione on 19/10/25.
//

/**
 * @file ape_processor.hpp
 * @brief Processor for Monkey's Audio (.ape) files.
 */

#ifndef CHISEL_APE_PROCESSOR_HPP
#define CHISEL_APE_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Recompresses Monkey's Audio files with MACLib at its two highest levels and extracts cover art.
     * @see https://github.com/Snesnopic/chisel/wiki/ApeProcessor
     */
    class ApeProcessor final : public IProcessor {
    public:
        // --- self-description ---
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "ApeProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 2> kMimes = { "audio/ape", "audio/x-ape" };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 1> kExts = { ".ape" };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
            return FileCategory::Audio;
        }

        // --- capabilities ---
        [[nodiscard]] bool can_recompress() const noexcept override { return true; }

        /**
         * @brief Reports that cover art extraction via AudioMetadataUtil is supported.
         * @return true
         */
        [[nodiscard]] bool can_extract_contents() const noexcept override { return true; }

        // --- operations ---

        /**
         * @brief Re-encodes APE audio at the insane and extra high levels, keeping the smaller file.
         * @param input Path to the source APE file.
         * @param output Path to write the recompressed APE file.
         * @param options Processing options (preserve_metadata keeps the tags and the original file's header and trailer).
         * @throws std::runtime_error if MACLib decoding or encoding fails.
         */
        void recompress(const std::filesystem::path& input,
                        const std::filesystem::path& output, const ProcessingOptions &options) override;

        /**
         * @brief Extracts embedded cover art from an APE file via AudioMetadataUtil.
         * @param input_path Path to the APE file.
         * @return ExtractedContent with cover art files, or std::nullopt if none found.
         */
        std::optional<ExtractedContent> prepare_extraction(
            const std::filesystem::path& input_path) override;

        /**
         * @brief Reinserts extracted cover art into a copy of the APE file via AudioMetadataUtil.
         * @param content Content descriptor from prepare_extraction.
         * @param options Unused.
         * @return Path to the finalized APE file, or an empty path on failure.
         */
        std::filesystem::path finalize_extraction(const ExtractedContent &content, const ProcessingOptions &options) override;

        // --- integrity check ---

        /**
         * @brief Decodes both APE files with MACLib CRC checks and compares audio parameters and 16/24/32-bit PCM.
         * @param a First APE file.
         * @param b Second APE file.
         * @return true if sample rate, channels, bit depth, and decoded PCM samples match.
         */
        [[nodiscard]] bool raw_equal(const std::filesystem::path &a, const std::filesystem::path &b) const override;
    };

} // namespace chisel

#endif // CHISEL_APE_PROCESSOR_HPP