//
// Created by Giuseppe Francione on 24/03/26.
//

/**
 * @file cfbf_processor.hpp
 * @brief Processor for CFBF (OLE Compound File Binary Format) containers.
 */

#ifndef CHISEL_CFBF_PROCESSOR_HPP
#define CHISEL_CFBF_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Compacts OLE/CFBF containers, with the pictures of Office files and the cabinets of installers inside.
     * @details cfbf::rewrite copies every reachable directory entry byte for byte (names, tree, CLSIDs, state bits,
     *          times) into a fresh version 3 layout and reads the result back; on Windows the storage API must also
     *          read the source and the result alike. A file either check refuses is left as it is.
     *          Then the pictures of Word, Excel and PowerPoint 97-2003 files, the Office Open XML documents embedded
     *          in them and the cabinets of MSI files are recompressed and put back, with every position and length
     *          that depends on them. Pictures of a file whose structure isn't followed to the last byte stay as
     *          they are.
     * @see https://github.com/Snesnopic/chisel/wiki/CfbfProcessor
     */
    class CfbfProcessor final : public IProcessor {
    public:
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "CfbfProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 6> kMimes = {
                "application/x-ole-storage",
                "application/msword",
                "application/vnd.ms-excel",
                "application/vnd.ms-powerpoint",
                "application/x-msi",
                "application/x-ms-spool"
            };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 31> kExts = {
                ".doc", ".xls", ".ppt", ".msi", ".msp", ".mst", ".pub", ".vsd",
                ".vss", ".vst", ".adp", ".mdt", ".mpd", ".mpp", ".mpt",
                ".rvt", ".sldasm", ".slddrw", ".sldprt", ".snt", ".thumbs.db",
                ".spl", ".dot", ".xlt", ".pps", ".fla", ".one", ".ost",
                ".rfa", ".rte", ".wps"
            };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] constexpr FileCategory get_category(const std::string_view extension) const noexcept override {
            return extension == ".thumbs.db" ? FileCategory::Database : FileCategory::Document;
        }

        [[nodiscard]] bool can_recompress() const noexcept override { return true; }

        [[nodiscard]] bool can_extract_contents() const noexcept override { return true; }

        /// @brief Returns true; putting the old pictures back in the rebuilt streams has to give the old streams.
        [[nodiscard]] bool checks_own_rebuild() const noexcept override { return true; }

        /// @brief Rewrites the compound file with no free space (cfbf::rewrite); a file it can't read is copied unchanged.
        void recompress(const std::filesystem::path& input,
                        const std::filesystem::path& output, const ProcessingOptions &options) override;

        /// @brief Takes out the pictures, embedded documents and cabinets found by office::open.
        std::optional<ExtractedContent> prepare_extraction(const std::filesystem::path& input_path) override;

        /// @brief Puts back what got smaller, and compresses the metafiles again; an empty path when nothing changes.
        std::filesystem::path finalize_extraction(const ExtractedContent& content, const ProcessingOptions& options) override;

        /// @brief Compares storages, streams and their metadata with cfbf::same_content, and on Windows through COM too.
        [[nodiscard]] bool raw_equal(const std::filesystem::path& a,
                                     const std::filesystem::path& b) const override;

        /**
         * @brief Checks for UTF-16LE DigitalSignature, _xmlsignatures, or _signatures directory entries.
         */
        [[nodiscard]] bool is_signed(const std::filesystem::path& file_path) const override;
    };

} // namespace chisel

#endif // CHISEL_CFBF_PROCESSOR_HPP