//
// Created by Giuseppe Francione on 24/12/26.
//

/**
 * @file aac_processor.hpp
 * @brief Processor for raw AAC files (ADTS).
 */

#ifndef CHISEL_AAC_PROCESSOR_HPP
#define CHISEL_AAC_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Repacks the AAC frames of ADTS files with aacpacker and extracts cover art via AudioMetadataUtil.
     */
    class AacProcessor final : public IProcessor {
    public:
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "AacProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 1> kMimes = { "audio/aac" };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 2> kExts = { ".aac", ".adts" };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
            return FileCategory::Audio;
        }

        [[nodiscard]] bool can_recompress() const noexcept override { return true; }
        [[nodiscard]] bool can_extract_contents() const noexcept override { return true; }

        /**
         * @brief Rewrites the frames that get smaller, each for the same spectrum; strips text tags if !preserve_metadata.
         * @throws std::runtime_error If the tags can't be removed or a file can't be written.
         */
        void recompress(const std::filesystem::path& input_path,
                        const std::filesystem::path& output_path, const ProcessingOptions& options) override;

        std::optional<ExtractedContent> prepare_extraction(const std::filesystem::path& input_path) override;

        std::filesystem::path finalize_extraction(const ExtractedContent& content, const ProcessingOptions& options) override;

        /// @brief Compares what every frame holds, and the tags byte for byte unless only their text is gone.
        [[nodiscard]] bool raw_equal(const std::filesystem::path& a, const std::filesystem::path& b) const override;

        /// @brief True when the file carries a C2PA manifest (ID3 GEOB frame).
        [[nodiscard]] bool is_signed(const std::filesystem::path& file_path) const override;
    };

} // namespace chisel

#endif // CHISEL_AAC_PROCESSOR_HPP
