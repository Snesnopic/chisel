//
// Created by Giuseppe Francione on 25/03/26.
//

/**
 * @file zstd_processor.hpp
 * @brief Declares ZstdProcessor for extracting and recompressing Zstandard streams.
 */

#ifndef CHISEL_ZSTD_PROCESSOR_HPP
#define CHISEL_ZSTD_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>
#include "file_type.hpp"

namespace chisel {

    /**
     * @brief Extracts Zstandard (.zst) streams to a temporary file and recompresses the payload at zstd level 22.
     * @see https://github.com/Snesnopic/chisel/wiki/ZstdProcessor
     */
    class ZstdProcessor final : public ContainerProcessor {
    public:
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "ZstdProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 2> kMimes = { "application/zstd", "application/x-zstd" };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 2> kExts = { ".zst", ".tzst" };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
            return FileCategory::Archive;
        }

        [[nodiscard]] bool can_extract_contents() const noexcept override { return true; }

        /// @brief Decompresses all concatenated zstd frames into a temporary file, returning nullopt if damaged.
        std::optional<ExtractedContent> prepare_extraction(const std::filesystem::path& input_path) override;

        /// @brief Compresses the extracted payload into a single .zst frame at zstd level 22.
        std::filesystem::path finalize_extraction(const ExtractedContent& content, const ProcessingOptions& options) override;
    };

} // namespace chisel

#endif // CHISEL_ZSTD_PROCESSOR_HPP