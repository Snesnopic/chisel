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
     * @brief Compacts OLE/CFBF containers on Windows by rebuilding streams into a fresh 512-byte-sector docfile.
     * @details Copies streams (<4096 B first) via COM IStorage, restores CLSIDs/times, and verifies structure; disabled off Windows.
     *          What the storage API lists, in the source and in the result, must match cfbf::read_directory, which reads
     *          the directory on its own: a file where they disagree is left as it is.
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

        [[nodiscard]] bool can_recompress() const noexcept override {
#ifdef _WIN32
            return true;
#else
            return false;
#endif
        }

        [[nodiscard]] bool can_extract_contents() const noexcept override { return false; }

        /// @brief Rebuilds the CFBF docfile via Windows COM IStorage (512 B sectors); copies unchanged off Windows.
        void recompress(const std::filesystem::path& input,
                        const std::filesystem::path& output, const ProcessingOptions &options) override;

        /// @brief Compares root/sub-storage CLSIDs and stream bytes via COM on Windows; unused off Windows.
        [[nodiscard]] bool raw_equal(const std::filesystem::path& a,
                                     const std::filesystem::path& b) const override;

        /**
         * @brief Checks for UTF-16LE DigitalSignature, _xmlsignatures, or _signatures directory entries.
         */
        [[nodiscard]] bool is_signed(const std::filesystem::path& file_path) const override;
    };

} // namespace chisel

#endif // CHISEL_CFBF_PROCESSOR_HPP