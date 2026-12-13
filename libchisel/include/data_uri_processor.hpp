//
// Created by Giuseppe Francione on 24/09/26.
//

/**
 * @file data_uri_processor.hpp
 * @brief Processor for HTML, CSS, and Markdown files with base64 data URIs.
 */

#ifndef CHISEL_DATA_URI_PROCESSOR_HPP
#define CHISEL_DATA_URI_PROCESSOR_HPP

#include "processor.hpp"
#include <array>

namespace chisel {

/**
 * @brief Extracts base64 image and font data URIs from HTML, CSS, and Markdown and reinserts smaller ones.
 * @details Leaves all surrounding markup and unchanged payloads byte-identical without minification.
 * @see https://github.com/Snesnopic/chisel/wiki/DataUriProcessor
 */
class DataUriProcessor final : public ContainerProcessor {
public:
    // --- self-description ---
    [[nodiscard]] std::string_view get_name() const noexcept override {
        return "DataUriProcessor";
    }

    [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
        static constexpr std::array<std::string_view, 3> kMimes = { "text/html", "text/css", "text/markdown" };
        return {kMimes.data(), kMimes.size()};
    }

    [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
        static constexpr std::array<std::string_view, 5> kExts = { ".html", ".htm", ".css", ".md", ".markdown" };
        return {kExts.data(), kExts.size()};
    }

    [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
    return FileCategory::Document;
    }

    // --- capabilities ---
    [[nodiscard]] bool can_extract_contents() const noexcept override { return true; }

    // --- operations ---

    /**
     * @brief Extracts each distinct canonical base64 image or font data URI payload to a temp file.
     * @param input_path Path to the text file.
     * @return ExtractedContent with the extracted payload files (possibly empty).
     */
    std::optional<ExtractedContent> prepare_extraction(const std::filesystem::path& input_path) override;

    /**
     * @brief Base64-encodes and splices back every extracted payload that shrank below its decoded size.
     * @param content ExtractedContent from prepare_extraction.
     * @param options Unused.
     * @return Path to the rebuilt temporary file, or an empty path if no payload shrank.
     */
    std::filesystem::path finalize_extraction(const ExtractedContent& content, const ProcessingOptions& options) override;

};

} // namespace chisel

#endif // CHISEL_DATA_URI_PROCESSOR_HPP
