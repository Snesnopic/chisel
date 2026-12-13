//
// Created by Giuseppe Francione on 31/05/26.
//

/**
 * @file vcf_processor.hpp
 * @brief Declares VcfProcessor for extracting and reinserting vCard photos.
 */

#ifndef CHISEL_VCF_PROCESSOR_HPP
#define CHISEL_VCF_PROCESSOR_HPP

#include "processor.hpp"
#include <vector>
#include <string>
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Extracts base64 PHOTO entries from vCard files and reinserts optimized images wrapped at 74 chars.
     *
     * @details This processor acts as a container, extracting Base64 encoded
     * photos from VCF files, allowing them to be optimized by other processors,
     * and re-integrating them into the VCF file.
     * @see https://github.com/Snesnopic/chisel/wiki/VcfProcessor
     */
    class VcfProcessor final : public ContainerProcessor {
    public:
        // --- self-description ---
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "VcfProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 2> kMimes = { "text/vcard", "text/x-vcard" };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 2> kExts = { ".vcf", ".vcard" };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
            return FileCategory::Document;
        }

        // --- capabilities ---
        [[nodiscard]] bool can_extract_contents() const noexcept override { return true; }

        // --- operations ---

        /**
         * @brief Extracts base64-encoded PHOTO; entries (encoding=b or encoding=base64) to temporary image files.
         *
         * @param input_path Path to the source vCard file.
         * @return ExtractedContent containing temporary files for each photo found.
         */
        std::optional<ExtractedContent> prepare_extraction(const std::filesystem::path& input_path) override;

        /**
         * @brief Re-encodes extracted photos to base64 folded at 74 columns using the file's original line endings.
         *
         * @param content The extracted content structure.
         * @param options Processing options.
         * @return Path to the rebuilt VCF file.
         */
        std::filesystem::path finalize_extraction(const ExtractedContent& content, const ProcessingOptions& options) override;

        // --- integrity check ---

    private:
        /**
         * @brief Byte range and header prefix of an extracted base64 PHOTO value in the vCard text.
         */
        struct PhotoPosition {
            std::size_t start;       ///< start of the Base64 string
            std::size_t end;         ///< end of the Base64 string
            std::string prefix; ///< the PHOTO;...: part
        };
    };

} // namespace chisel

#endif // CHISEL_VCF_PROCESSOR_HPP
