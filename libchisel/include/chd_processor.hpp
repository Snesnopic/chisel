//
// Created by Giuseppe Francione on 28/11/26.
//

/**
 * @file chd_processor.hpp
 * @brief Processor for MAME CHD (Compressed Hunks of Data) v5 disc and disk images.
 */

#ifndef CHISEL_CHD_PROCESSOR_HPP
#define CHISEL_CHD_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Recompresses every hunk of a CHD v5 with the smallest of the codecs its header lists.
     *
     * @details Hunks in lzma, zlib, huff, flac, cdlz, cdzl and cdfl, and uncompressed ones, are decoded and
     * encoded again with a harder search (LZMA nice lengths, zopfli, FLAC precision and model search); a
     * hunk keeps its own bytes unless a candidate is smaller and decodes back to the same data. The codec
     * list, hunk size, header, metadata and SHA-1s stay as they are, so chdman and libchdr read the result.
     */
    class ChdProcessor final : public IProcessor {
    public:
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "ChdProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 1> kMimes = { "application/x-mame-chd" };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 1> kExts = { ".chd" };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] bool can_recompress() const noexcept override { return true; }
        [[nodiscard]] bool can_extract_contents() const noexcept override { return false; }

        void recompress(const std::filesystem::path& input_path,
                        const std::filesystem::path& output_path, const ProcessingOptions& options) override;

        std::optional<ExtractedContent> prepare_extraction(const std::filesystem::path&) override {
            return std::nullopt;
        }

        std::filesystem::path finalize_extraction(const ExtractedContent&, const ProcessingOptions&) override {
            return {};
        }

        [[nodiscard]] std::string get_raw_checksum(const std::filesystem::path&) const override { return ""; }

        /// Decodes every hunk of both files, regenerating CD sector ECC, and compares the data.
        [[nodiscard]] bool raw_equal(const std::filesystem::path& a, const std::filesystem::path& b) const override;
    };

} // namespace chisel

#endif // CHISEL_CHD_PROCESSOR_HPP
