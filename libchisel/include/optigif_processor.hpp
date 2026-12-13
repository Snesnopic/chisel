//
// Created by Giuseppe Francione on 15/08/26.
//

/**
 * @file optigif_processor.hpp
 * @brief Declares OptigifProcessor for GIF files.
 */

#ifndef CHISEL_OPTIGIF_PROCESSOR_HPP
#define CHISEL_OPTIGIF_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

/**
 * @brief Losslessly recompresses GIFs with optigif (restructure, LZW restart search at alignment 640).
 * @see https://github.com/Snesnopic/chisel/wiki/OptigifProcessor
 */
class OptigifProcessor final : public IProcessor {
public:
    // --- self-description ---
    [[nodiscard]] std::string_view get_name() const noexcept override {
        return "OptigifProcessor";
    }

    [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
        static constexpr std::array<std::string_view, 1> kMimes = { "image/gif" };
        return {kMimes.data(), kMimes.size()};
    }

    [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
        static constexpr std::array<std::string_view, 1> kExts = { ".gif" };
        return {kExts.data(), kExts.size()};
    }

    [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
    return FileCategory::Image;
    }

    // --- capabilities ---
    [[nodiscard]] bool can_recompress() const noexcept override { return true; }
    [[nodiscard]] bool can_extract_contents() const noexcept override { return false; }

    // --- operations ---

    /**
     * @brief Runs optigif::recompress_file() with restructure, LZW restart search (alignment 640), and pool sharing.
     * @param input Path to the source GIF file.
     * @param output Path to write the optimized GIF file.
     * @param options Processing options.
     * @throws std::runtime_error if optigif fails to read or process the file.
     */
    void recompress(const std::filesystem::path& input,
                    const std::filesystem::path& output, const ProcessingOptions &options) override;

    /**
     * @brief Compares played canvas sequences and durations of both GIFs via gif_animations_equal().
     * @param a First GIF file.
     * @param b Second GIF file.
     * @return true if both GIFs play back identical canvases and durations.
     */
    [[nodiscard]] bool raw_equal(const std::filesystem::path &a, const std::filesystem::path &b) const override;

    // --- integrity check ---

    /**
     * @brief True when the image carries a C2PA manifest (application extension).
     */
    [[nodiscard]] bool is_signed(const std::filesystem::path& file_path) const override;
};

} // namespace chisel

#endif //CHISEL_OPTIGIF_PROCESSOR_HPP
