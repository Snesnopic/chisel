//
// Created by Giuseppe Francione on 05/06/26.
//

/**
 * @file cab_processor.hpp
 * @brief Processor for Microsoft Cabinet (.cab, .xsn) files.
 */

#ifndef CHISEL_CAB_PROCESSOR_HPP
#define CHISEL_CAB_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

/**
 * @brief Recompresses MSZIP blocks in MSCF cabinets with zopfli, each one matching into the blocks before it.
 * @details Skips multi-volume, signed, or per-folder/data reserved CABs; copies non-MSZIP folders verbatim.
 * @see https://github.com/Snesnopic/chisel/wiki/CabProcessor
 */
class CabProcessor final : public IProcessor {
public:
    // --- self-description ---

    [[nodiscard]] std::string_view get_name() const noexcept override {
        return "CabProcessor";
    }
    [[nodiscard]] std::string_view zopfli_format() const noexcept override { return "cab"; }

    [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
        static constexpr std::array<std::string_view, 2> kMimes = {
            "application/vnd.ms-cab-compressed",
            "application/x-cab"
        };
        return {kMimes.data(), kMimes.size()};
    }

    [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
        static constexpr std::array<std::string_view, 2> kExts = { ".cab", ".xsn" };
        return {kExts.data(), kExts.size()};
    }

    [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
    return FileCategory::Archive;
    }

    // --- capabilities ---

    [[nodiscard]] bool can_recompress() const noexcept override { return true; }
    [[nodiscard]] bool can_extract_contents() const noexcept override { return false; }

    // --- operations ---

    /// @brief Recompresses MSZIP CFDATA blocks with zopfli, stripping empty RESERVE headers if smaller.
    void recompress(const std::filesystem::path& input_path,
                    const std::filesystem::path& output_path,
                    const ProcessingOptions& options) override;

    // --- integrity check ---

    /// @brief Compares decompressed MSZIP blocks and verbatim non-MSZIP blocks across all CAB folders.
    [[nodiscard]] bool raw_equal(const std::filesystem::path& a,
                                 const std::filesystem::path& b) const override;

};

} // namespace chisel

#endif // CHISEL_CAB_PROCESSOR_HPP
