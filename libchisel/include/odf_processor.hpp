//
// Created by Giuseppe Francione on 19/10/25.
//

/**
 * @file odf_processor.hpp
 * @brief Defines the IProcessor implementation for OpenDocument Format (ODF) files.
 */

#ifndef CHISEL_ODF_PROCESSOR_HPP
#define CHISEL_ODF_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Implements IProcessor for OpenDocument Format (ODF) files.
     *
     * @details This processor handles .odt, .ods, .odp, and .odg files.
     * It treats them as ZIP archives and extracts their contents; embedded
     * parts (images, etc.) are optimized independently by the executor
     * recursing into each extracted file. finalize_extraction() re-zips
     * everything at maximum deflate, keeping the mandatory "mimetype"
     * entry uncompressed as required by the ODF spec.
     */
    class OdfProcessor final : public ContainerProcessor {
    public:
        // --- self-description ---
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "OdfProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 6> kMimes = {
                "application/vnd.oasis.opendocument.text",
                "application/vnd.oasis.opendocument.spreadsheet",
                "application/vnd.oasis.opendocument.presentation",
                "application/vnd.oasis.opendocument.graphics",
                "application/vnd.oasis.opendocument.formula",
                "application/vnd.oasis.opendocument.database"
            };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 6> kExts = { ".odt", ".ods", ".odp", ".odg", ".odf", ".odb" };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
            return FileCategory::Document;
        }

        // --- capabilities ---

        /**
         * @brief This processor extracts files from ODF archives.
         * @return true
         */
        [[nodiscard]] bool can_extract_contents() const noexcept override { return true; }
        [[nodiscard]] bool checks_own_rebuild() const noexcept override { return true; }

        // --- operations ---

        /**
         * @brief Extracts all files from the ODF (ZIP) container.
         *
         * Uses libarchive to unzip the .odt/.ods/etc. file into
         * a temporary directory.
         *
         * @param input_path Path to the ODF file.
         * @return An ExtractedContent struct.
         */
        std::optional<ExtractedContent> prepare_extraction(
            const std::filesystem::path& input_path) override;

        /**
         * @brief Rebuilds the ODF archive from the (possibly already
         * independently optimized) extracted files.
         *
         * Walks the temp directory and re-zips every file and directory
         * found there. The `mimetype` entry is stored uncompressed (as
         * required by the ODF standard); every other entry uses libarchive's
         * own maximum-level deflate (libarchive's zip writer applies
         * compression per its current writer-wide mode, not per entry, so
         * pre-compressing e.g. with zopfli and writing under "store" would
         * embed raw deflate bytes in an entry flagged uncompressed --
         * corrupting the file for any standards-compliant reader).
         *
         * @param content The ExtractedContent struct from `prepare_extraction`.
         * @param options Processing options (e.g. metadata preservation).
         * @return Path to the newly created temporary ODF file.
         * @throws std::runtime_error if archive creation fails.
         */
        std::filesystem::path finalize_extraction(const ExtractedContent &content, const ProcessingOptions &options) override;

        // --- integrity check ---

        /**
         * @brief True when the document holds ODF digital signatures.
         */
        [[nodiscard]] bool is_signed(const std::filesystem::path& file_path) const override;
    };

} // namespace chisel

#endif // CHISEL_ODF_PROCESSOR_HPP