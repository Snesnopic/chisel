//
// Created by Giuseppe Francione on 26/03/26.
//

/**
 * @file gft_processor.hpp
 * @brief Container processor for GFT files wrapping an embedded image.
 */

#ifndef CHISEL_GFT_PROCESSOR_HPP
#define CHISEL_GFT_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>
#include "file_type.hpp"

namespace chisel {

    /**
     * @brief Extracts and re-wraps the embedded image payload inside GFT containers.
     * @see https://github.com/Snesnopic/chisel/wiki/GftProcessor
     */
    class GftProcessor final : public ContainerProcessor {
    public:
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "GftProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            // GFT doesn't have an official MIME, we match by extension fallback
            static constexpr std::array<std::string_view, 1> kMimes = { "application/x-gft" };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 1> kExts = { ".gft" };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
            return FileCategory::Image;
        }

        [[nodiscard]] bool can_extract_contents() const noexcept override { return true; }

        /// @brief Extracts the payload after the GFT header (magic "TGF") as a PNG, JPEG, GIF, or raw binary.
        std::optional<ExtractedContent> prepare_extraction(const std::filesystem::path& input_path) override;

        /// @brief Rebuilds the GFT file by prepending the original header to the optimized payload.
        std::filesystem::path finalize_extraction(const ExtractedContent& content, const ProcessingOptions& options) override;
    };

} // namespace chisel

#endif // CHISEL_GFT_PROCESSOR_HPP
