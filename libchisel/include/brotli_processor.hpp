//
// Created by Giuseppe Francione on 24/03/26.
//

/**
 * @file brotli_processor.hpp
 * @brief Processor for Brotli (.br) compressed streams.
 */

#ifndef CHISEL_BROTLI_PROCESSOR_HPP
#define CHISEL_BROTLI_PROCESSOR_HPP

#include "processor.hpp"
#include "file_type.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Extracts Brotli streams for recursive processing and re-encodes at quality 11, window 24.
     * @see https://github.com/Snesnopic/chisel/wiki/BrotliProcessor
     */
    class BrotliProcessor final : public ContainerProcessor {
    public:
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "BrotliProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 2> kMimes = { "application/x-brotli", "application/brotli" };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 1> kExts = { ".br" };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
            return FileCategory::Archive;
        }

        [[nodiscard]] bool can_extract_contents() const noexcept override { return true; }

        /// @brief Decodes a Brotli stream to a temp file, returning std::nullopt if truncated or trailed.
        std::optional<ExtractedContent> prepare_extraction(const std::filesystem::path& input_path) override;

        /// @brief Re-encodes the extracted payload with BrotliEncoderCompress at quality 11 and lgwin 24.
        std::filesystem::path finalize_extraction(const ExtractedContent& content, const ProcessingOptions& options) override;
    };

} // namespace chisel

#endif // CHISEL_BROTLI_PROCESSOR_HPP