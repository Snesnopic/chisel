//
// Created by Giuseppe Francione on 19/10/25.
//

/**
 * @file odf_processor.hpp
 * @brief Declares OdfProcessor for OpenDocument Format (ODF) ZIP packages.
 */

#ifndef CHISEL_ODF_PROCESSOR_HPP
#define CHISEL_ODF_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Extracts ODF ZIP entries and rewrites the archive via zip_rewriter (libarchive level 9 fallback).
     * @details Preserves stored entries such as mimetype (deflate_stored = false) and verifies rebuilt archives.
     * @see https://github.com/Snesnopic/chisel/wiki/OdfProcessor
     */
    class OdfProcessor final : public ContainerProcessor {
    public:
        // --- self-description ---
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "OdfProcessor";
        }
        [[nodiscard]] std::string_view zopfli_format() const noexcept override { return "zip"; }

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
         * @brief Returns true; extracts ODF ZIP package entries for optimization.
         * @return true
         */
        [[nodiscard]] bool can_extract_contents() const noexcept override { return true; }
        /// @brief Returns true; finalize_extraction() verifies the rebuilt archive before returning.
        [[nodiscard]] bool checks_own_rebuild() const noexcept override { return true; }

        // --- operations ---

        /**
         * @brief Extracts ODF entries via read_zip_manifest(), falling back to read_archive_manifest() (zip only).
         * @param input_path Path to the ODF file.
         * @return An ExtractedContent struct, or std::nullopt if unreadable.
         */
        std::optional<ExtractedContent> prepare_extraction(
            const std::filesystem::path& input_path) override;

        /**
         * @brief Rebuilds the ODF via rewrite_zip (deflate_stored=false) or libarchive deflate 9 and verifies read-back.
         * @param content The ExtractedContent struct from `prepare_extraction`.
         * @param options Processing options (e.g. metadata preservation).
         * @return Path to the newly created temporary ODF file.
         * @throws std::runtime_error if archive creation or verification fails.
         */
        std::filesystem::path finalize_extraction(const ExtractedContent &content, const ProcessingOptions &options) override;

        // --- integrity check ---

        /**
         * @brief True when archive_is_signed() detects digital signatures in the package.
         */
        [[nodiscard]] bool is_signed(const std::filesystem::path& file_path) const override;
    };

} // namespace chisel

#endif // CHISEL_ODF_PROCESSOR_HPP