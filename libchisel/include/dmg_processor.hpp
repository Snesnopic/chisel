//
// Created by Giuseppe Francione on 24/12/26.
//

/**
 * @file dmg_processor.hpp
 * @brief Processor for compressed Apple disk images (UDIF).
 */

#ifndef CHISEL_DMG_PROCESSOR_HPP
#define CHISEL_DMG_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Recompresses the zlib and bzip2 blocks of DMG images, and stored ones like the others.
     * @details Verifies every block, and rewrites only their positions, sizes and types in the tables of the property list.
     */
    class DmgProcessor final : public IProcessor {
    public:
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "DmgProcessor";
        }
        [[nodiscard]] std::string_view zopfli_format() const noexcept override { return "dmg"; }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 1> kMimes = { "application/x-apple-diskimage" };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 1> kExts = { ".dmg" };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
            return FileCategory::Archive;
        }

        [[nodiscard]] bool can_recompress() const noexcept override { return true; }
        [[nodiscard]] bool can_extract_contents() const noexcept override { return false; }

        /// @brief Recompresses the blocks with zopfli, libdeflate or bzip2, and verifies the written tables.
        void recompress(const std::filesystem::path& input_path,
                        const std::filesystem::path& output_path, const ProcessingOptions& options) override;

        /// @brief Checks whether the image has a code signature.
        [[nodiscard]] bool is_signed(const std::filesystem::path& file_path) const override;

        /// @brief Compares trailers, property lists, block tables and decoded blocks of both images.
        [[nodiscard]] bool raw_equal(const std::filesystem::path& a, const std::filesystem::path& b) const override;
    };

} // namespace chisel

#endif // CHISEL_DMG_PROCESSOR_HPP
