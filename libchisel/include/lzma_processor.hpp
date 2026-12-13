/**
 * @file lzma_processor.hpp
 * @brief Stream container processor for .xz and legacy .lzma files using liblzma.
 */

#ifndef CHISEL_LZMA_PROCESSOR_HPP
#define CHISEL_LZMA_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>
#include "file_type.hpp"

namespace chisel {

    /**
     * @brief Decompresses .xz and .lzma streams and repacks at preset 9e, testing BCJ filters for .xz.
     * @see https://github.com/Snesnopic/chisel/wiki/LzmaProcessor
     */
    class LzmaProcessor final : public ContainerProcessor {
    public:
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "LzmaProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 2> kMimes = { "application/x-xz", "application/x-lzma" };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 2> kExts = { ".xz", ".lzma" };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
            return FileCategory::Archive;
        }

        [[nodiscard]] bool can_extract_contents() const noexcept override { return true; }

        /// @brief Decodes concatenated .xz or legacy .lzma streams via lzma_auto_decoder into a temp file.
        std::optional<ExtractedContent> prepare_extraction(const std::filesystem::path& input_path) override;

        /// @brief Repacks .lzma or .xz at preset 9e, choosing the smallest of raw, predicted BCJ, and source filters.
        std::filesystem::path finalize_extraction(const ExtractedContent& content, const ProcessingOptions& options) override;
    };

} // namespace chisel

#endif // CHISEL_LZMA_PROCESSOR_HPP