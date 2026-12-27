//
// Created by Giuseppe Francione on 19/10/25.
//

/**
 * @file pdf_processor.hpp
 * @brief Declares PdfProcessor and PdfImageLayout for PDF files.
 */

#ifndef CHISEL_PDF_PROCESSOR_HPP
#define CHISEL_PDF_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <optional>
#include <string_view>
#include <span>
#include <unordered_map>
#include <filesystem>
#include <vector>

namespace chisel {

/**
 * @brief Sample layout of a PDF image, as its dictionary declares it.
 */
struct PdfImageLayout {
    int width = 0;
    int height = 0;
    int colors = 0; ///< Samples per pixel
    int bits = 0;   ///< Bits per sample
};

/**
 * @brief Optimizes PDFs via qpdf and Zopfli: merges duplicate streams, extracts assets, and re-flates streams.
 * @details Runs extraction in prepare_extraction() and all stream recompression plus rebuild checks in finalize_extraction().
 * @see https://github.com/Snesnopic/chisel/wiki/PdfProcessor
 */
class PdfProcessor final : public ContainerProcessor {
public:
    [[nodiscard]] std::string_view get_name() const noexcept override {
        return "PdfProcessor";
    }
    [[nodiscard]] std::string_view zopfli_format() const noexcept override { return "pdf"; }

    [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
        static constexpr std::array<std::string_view,1> kMimes = { "application/pdf" };
        return {kMimes.data(), kMimes.size()};
    }

    [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
        static constexpr std::array<std::string_view,1> kExts = { ".pdf" };
        return {kExts.data(), kExts.size()};
    }

    [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
    return FileCategory::Document;
    }

    /**
     * @brief Returns true; extracts embedded files, images, and metadata streams.
     * @return true
     */
    [[nodiscard]] bool can_extract_contents() const noexcept override { return true; }
    /// @brief Returns true; finalize_extraction() compares the rebuilt PDF object tree against the source.
    [[nodiscard]] bool checks_own_rebuild() const noexcept override { return true; }

    /**
     * @brief Extracts JPEG/JP2, XMP, embedded files, and PNG-wrapped images after merging duplicates; skips RC4 v4+.
     * @param input_path Path to the PDF file.
     * @return ExtractedContent with extracted asset paths and PdfState, or std::nullopt if skipped.
     */
    std::optional<ExtractedContent> prepare_extraction(const std::filesystem::path& input_path) override;

    /**
     * @brief Reinjects assets, re-flates streams via Zopfli (200 KB split), writes with QPDFWriter, and verifies.
     * @param content The ExtractedContent struct from `prepare_extraction`.
     * @param options Processing options (e.g. metadata preservation).
     * @return Path to the newly created temporary PDF file.
     * @throws std::runtime_error if qpdf or rebuild verification fails.
     */
    std::filesystem::path finalize_extraction(const ExtractedContent &content, const ProcessingOptions &options) override;

    /**
     * @brief True when the file contains "/ByteRange" (indicating a PDF signature dictionary).
     */
    [[nodiscard]] bool is_signed(const std::filesystem::path& file_path) const override;

private:
    /**
     * @brief Metadata and extraction paths tracked per PDF stream object.
     */
    struct StreamInfo {
        bool decodable = false;       ///< True if qpdf could decode the stream
        bool has_decode_parms = false;///< True if stream has /DecodeParms
        std::filesystem::path file;   ///< Path to the extracted raw stream data
        uintmax_t original_size = 0;  ///< Tracking for injection criteria
        std::optional<PdfImageLayout> image; ///< Set when the image's samples went out as a PNG
        uintmax_t png_size = 0;       ///< Size of that PNG as written
    };

    /**
     * @brief Extraction state mapping PDF object IDs to StreamInfo records.
     */
    struct PdfState {
        std::unordered_map<int, StreamInfo> streams; ///< Info for each object index
        std::filesystem::path temp_dir;  ///< The temp dir holding extracted streams
    };
};

} // namespace chisel

#endif // CHISEL_PDF_PROCESSOR_HPP