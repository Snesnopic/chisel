//
// Created by Giuseppe Francione on 11/06/26.
//

/**
 * @file stl_processor.hpp
 * @brief Declares StlProcessor for converting ASCII STL models to binary STL.
 */

#ifndef CHISEL_STL_PROCESSOR_HPP
#define CHISEL_STL_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

/**
 * @brief Converts ASCII STL files to 50-byte-per-triangle binary STL and optionally zeroes binary headers.
 *
 * @details Converts ASCII STL files to the compact binary format, which is
 * geometrically lossless (coordinates preserved to IEEE 754 float32 precision).
 * Binary STL files are passed through unchanged; if @p preserve_metadata is
 * false, the 80-byte free-form header is zeroed to remove authoring tool info.
 * @see https://github.com/Snesnopic/chisel/wiki/StlProcessor
 */
class StlProcessor final : public IProcessor {
public:
    // --- self-description ---

    [[nodiscard]] std::string_view get_name() const noexcept override {
        return "StlProcessor";
    }

    [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
        static constexpr std::array<std::string_view, 2> kMimes = {
            "model/stl", "model/x.stl-ascii"
        };
        return {kMimes.data(), kMimes.size()};
    }

    [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
        static constexpr std::array<std::string_view, 1> kExts = { ".stl" };
        return {kExts.data(), kExts.size()};
    }

    [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
    return FileCategory::Document;
    }

    // --- capabilities ---

    [[nodiscard]] bool can_recompress() const noexcept override { return true; }
    [[nodiscard]] bool can_extract_contents() const noexcept override { return false; }

    // --- operations ---

    /// @brief Converts ASCII STL to binary STL; zeroes the 80-byte binary header when preserve_metadata is false.
    void recompress(const std::filesystem::path& input_path,
                    const std::filesystem::path& output_path,
                    const ProcessingOptions& options) override;

    // --- integrity check ---

    /// @brief Compares parsed triangles: exact float32 vertices, normals within 1e-5, and exact uint16 attributes.
    [[nodiscard]] bool raw_equal(const std::filesystem::path& a,
                                 const std::filesystem::path& b) const override;
};

} // namespace chisel

#endif // CHISEL_STL_PROCESSOR_HPP
