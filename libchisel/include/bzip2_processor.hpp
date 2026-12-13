//
// Created by Giuseppe Francione on 25/03/26.
//

/**
 * @file bzip2_processor.hpp
 * @brief Processor for bzip2 (.bz2) compressed streams.
 */

#ifndef CHISEL_BZIP2_PROCESSOR_HPP
#define CHISEL_BZIP2_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>
#include "file_type.hpp"

namespace chisel {

    /**
     * @brief Extracts concatenated bzip2 streams for recursive processing and re-encodes at block size 9.
     * @see https://github.com/Snesnopic/chisel/wiki/Bzip2Processor
     */
    class Bzip2Processor final : public ContainerProcessor {
    public:
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "Bzip2Processor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 1> kMimes = { "application/x-bzip2" };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 1> kExts = { ".bz2" };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
            return FileCategory::Archive;
        }

        [[nodiscard]] bool can_extract_contents() const noexcept override { return true; }

        /// @brief Decodes all concatenated bzip2 streams to a temp file, or returns std::nullopt if damaged.
        std::optional<ExtractedContent> prepare_extraction(const std::filesystem::path& input_path) override;

        /// @brief Re-encodes the extracted payload with bzlib at blockSize100k 9 and default workFactor 0.
        std::filesystem::path finalize_extraction(const ExtractedContent& content, const ProcessingOptions& options) override;
    };

} // namespace chisel

#endif // CHISEL_BZIP2_PROCESSOR_HPP