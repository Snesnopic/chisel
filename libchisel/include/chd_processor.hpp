//
// Created by Giuseppe Francione on 28/11/26.
//

/**
 * @file chd_processor.hpp
 * @brief Processor for MAME CHD v5 disc and disk images.
 */

#ifndef CHISEL_CHD_PROCESSOR_HPP
#define CHISEL_CHD_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Recompresses CHD v5 hunks with LZMA1, libdeflate/zopfli, and FLAC across header-listed codecs.
     * @details Retries lzma, zlib, huff, flac, cdlz, cdzl, cdfl, avhu, and raw hunks in 64 MiB batches, keeping header, metadata, and SHA-1s intact.
     * @see https://github.com/Snesnopic/chisel/wiki/ChdProcessor
     */
    class ChdProcessor final : public IProcessor {
    public:
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "ChdProcessor";
        }
        [[nodiscard]] std::string_view zopfli_format() const noexcept override { return "chd"; }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 1> kMimes = { "application/x-mame-chd" };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 1> kExts = { ".chd" };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
            return FileCategory::Archive;
        }

        [[nodiscard]] bool can_recompress() const noexcept override { return true; }
        [[nodiscard]] bool can_extract_contents() const noexcept override { return false; }

        /// @brief Recompresses CHD v5 hunks using LZMA1 (nice 16..273), libdeflate 12/zopfli, and FLAC level 8.
        void recompress(const std::filesystem::path& input_path,
                        const std::filesystem::path& output_path, const ProcessingOptions& options) override;

        /// @brief Compares headers, metadata, and decoded hunks (with CD ECC regenerated) and CRC-16s.
        [[nodiscard]] bool raw_equal(const std::filesystem::path& a, const std::filesystem::path& b) const override;
    };

} // namespace chisel

#endif // CHISEL_CHD_PROCESSOR_HPP
