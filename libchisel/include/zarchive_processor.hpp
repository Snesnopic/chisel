//
// Created by Giuseppe Francione on 29/11/26.
//

/**
 * @file zarchive_processor.hpp
 * @brief Declares ZarchiveProcessor for ZArchive (.wua, .zar) block recompression.
 */

#ifndef CHISEL_ZARCHIVE_PROCESSOR_HPP
#define CHISEL_ZARCHIVE_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Recompresses 64 KiB ZArchive blocks with zstd levels 19 and 22, updating offsets and SHA-256.
     *
     * @details Each 64 KiB block is decoded and encoded again at zstd levels 19 and 22 (with
     * contentSizeFlag=0), keeping its stored bytes unless a candidate is smaller and decodes
     * back to the same data. Names, file tree and metadata are copied as they are; the offset
     * records, section offsets and the footer's SHA-256 are written anew.
     * @see https://github.com/Snesnopic/chisel/wiki/ZarchiveProcessor
     */
    class ZarchiveProcessor final : public IProcessor {
    public:
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "ZarchiveProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 1> kMimes = { "application/x-zarchive" };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 2> kExts = { ".wua", ".zar" };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
            return FileCategory::Archive;
        }

        [[nodiscard]] bool can_recompress() const noexcept override { return true; }
        [[nodiscard]] bool can_extract_contents() const noexcept override { return false; }

        /// @brief Recompresses 64 KiB blocks with zstd 19/22, verifies decode-back, and updates records and SHA-256.
        void recompress(const std::filesystem::path& input_path,
                        const std::filesystem::path& output_path, const ProcessingOptions& options) override;

        /// @brief Compares decoded 64 KiB blocks, names, tree, and metadata, and checks b's footer SHA-256.
        [[nodiscard]] bool raw_equal(const std::filesystem::path& a, const std::filesystem::path& b) const override;
    };

} // namespace chisel

#endif // CHISEL_ZARCHIVE_PROCESSOR_HPP
