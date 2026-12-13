//
// Created by Giuseppe Francione on 26/03/26.
//

/**
 * @file ico_processor.hpp
 * @brief Container processor for Windows ICO and CUR icon files.
 */

#ifndef CHISEL_ICO_PROCESSOR_HPP
#define CHISEL_ICO_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>
#include "file_type.hpp"

namespace chisel {

    /**
     * @brief Extracts the PNG entries of ICO/CUR files and rebuilds the icon directory after optimization; DIB entries stay as they are.
     * @see https://github.com/Snesnopic/chisel/wiki/IcoProcessor
     */
    class IcoProcessor final : public ContainerProcessor {
    public:
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "IcoProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 2> kMimes = {
                "image/x-icon",
                "image/vnd.microsoft.icon"
            };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 2> kExts = { ".ico", ".cur" };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
            return FileCategory::Image;
        }

        [[nodiscard]] bool can_extract_contents() const noexcept override { return true; }

        /// @brief Extracts the PNG entries of an ICO/CUR and keeps every DIB entry's bytes for the rebuild.
        std::optional<ExtractedContent> prepare_extraction(const std::filesystem::path& input_path) override;

        /// @brief Rebuilds the ICO/CUR directory with the optimized PNG entries and the original DIB entries.
        std::filesystem::path finalize_extraction(const ExtractedContent& content, const ProcessingOptions& options) override;
    };

} // namespace chisel

#endif // CHISEL_ICO_PROCESSOR_HPP