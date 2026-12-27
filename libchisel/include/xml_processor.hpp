//
// Created by Giuseppe Francione on 22/02/26.
//

/**
 * @file xml_processor.hpp
 * @brief Declares XmlProcessor for XML minification and embedded data URI extraction.
 */

#ifndef CHISEL_XML_PROCESSOR_HPP
#define CHISEL_XML_PROCESSOR_HPP

#include "processor.hpp"
#include <array>

namespace chisel {

/**
 * @brief Minifies ASCII-compatible XML markup and extracts embedded base64 data URI assets.
 *
 * @details Minifies by dropping whitespace inside tags and around the root element,
 * leaving text, attribute values, comments, CDATA and the DOCTYPE byte-identical,
 * and extracts the base64 images and fonts embedded as data URIs and the files held by the
 * elements of FictionBook, flat OpenDocument, Word 2003 XML and flat Office Open XML.
 * Documents whose encoding isn't ASCII-compatible (e.g. UTF-16) are left untouched.
 * @see https://github.com/Snesnopic/chisel/wiki/XmlProcessor
 */
class XmlProcessor : public IProcessor {
public:
    // --- self-description ---

    [[nodiscard]] std::string_view get_name() const noexcept override {
        return "XmlProcessor";
    }

    [[nodiscard]] std::span<const std::string_view, std::dynamic_extent>
    get_supported_mime_types() const noexcept override {
        static constexpr std::array<std::string_view, 16> mimes = {
            "application/xml",
            "text/xml",
            "text/xsl",
            "application/xhtml+xml",
            "image/svg+xml",
            "application/vnd.google-earth.kml+xml",
            "application/gpx+xml",
            "model/vnd.collada+xml",
            "application/rss+xml",
            "application/atom+xml",
            "application/rdf+xml",
            "application/x-fictionbook+xml",
            "application/vnd.oasis.opendocument.text-flat-xml",
            "application/vnd.oasis.opendocument.spreadsheet-flat-xml",
            "application/vnd.oasis.opendocument.presentation-flat-xml",
            "application/vnd.oasis.opendocument.graphics-flat-xml"
        };
        return {mimes};
    }

    [[nodiscard]] std::span<const std::string_view, std::dynamic_extent>
    get_supported_extensions() const noexcept override {
        static constexpr std::array<std::string_view, 16> exts = {
            ".xml",
            ".xhtml",
            ".svg",
            ".kml",
            ".gpx",
            ".dae",
            ".rss",
            ".atom",
            ".xmp",
            ".fb2",
            ".fodt",
            ".fods",
            ".fodp",
            ".fodg",
            ".xsl",
            ".xslt"
        };
        return {exts};
    }

    [[nodiscard]] constexpr FileCategory get_category(const std::string_view extension) const noexcept override {
        return extension == ".svg" ? FileCategory::Image : FileCategory::Document;
    }

    // --- capabilities ---

    [[nodiscard]] bool can_recompress() const noexcept override { return true; }
    [[nodiscard]] bool can_extract_contents() const noexcept override { return true; }

    // --- operations ---

    /**
     * @brief Minifies ASCII-compatible well-formed XML tags/prolog whitespace, or copies the input unchanged.
     * @param input_path path to the original XML file.
     * @param output_path path where the minified XML should be written.
     * @param options Processing options.
     */
    void recompress(const std::filesystem::path& input_path,
                    const std::filesystem::path& output_path, const ProcessingOptions &options) override;

    /**
     * @brief Extracts distinct base64 image and font data URIs into temporary files via extract_data_uris().
     * @param input_path path to the XML file.
     * @return ExtractedContent containing paths to extracted binary assets (empty list if none found).
     */
    std::optional<ExtractedContent> prepare_extraction(
        const std::filesystem::path& input_path) override;

    /**
     * @brief Reinserts any data URI payloads that shrank into the XML text via reinsert_data_uris().
     * @param content the ExtractedContent struct with processor state and file paths.
     * @param options Processing options (e.g. metadata preservation).
     * @return path to the rebuilt XML file, or an empty path if no asset changed.
     */
    std::filesystem::path finalize_extraction(const ExtractedContent& content, const ProcessingOptions &options) override;

    // --- integrity check ---

    /**
     * @brief Checks byte equality or compares pugixml trees verbatim (nodes, depths, names, values, attributes).
     * @param a first XML file.
     * @param b second XML file.
     * @return true if the documents are equivalent.
     */
    [[nodiscard]] bool raw_equal(const std::filesystem::path& a,
                                 const std::filesystem::path& b) const override;

    /**
     * @brief Returns true when the XML contains an xmldsig or C2PA manifest namespace URI.
     */
    [[nodiscard]] bool is_signed(const std::filesystem::path& file_path) const override;
};

} // namespace chisel

#endif // CHISEL_XML_PROCESSOR_HPP