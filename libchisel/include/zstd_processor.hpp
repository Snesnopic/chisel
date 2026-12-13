//
// Created by Giuseppe Francione on 25/03/26.
//

/**
 * @file zstd_processor.hpp
 * @brief Processor for ZSTD files.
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
     * @brief Processor implementation for Zstd files.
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

        std::optional<ExtractedContent> prepare_extraction(const std::filesystem::path& input_path) override;

        std::filesystem::path finalize_extraction(const ExtractedContent& content, const ProcessingOptions& options) override;
    };

} // namespace chisel

#endif // CHISEL_ZSTD_PROCESSOR_HPP