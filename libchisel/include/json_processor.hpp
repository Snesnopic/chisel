//
// Created by Giuseppe Francione on 04/06/26.
//

/**
 * @file json_processor.hpp
 * @brief JSON minifier processor using yyjson.
 */

#ifndef CHISEL_JSON_PROCESSOR_HPP
#define CHISEL_JSON_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

/**
 * @brief Minifies strict JSON files with yyjson while keeping numeric literals verbatim.
 * @details Non-strict inputs (such as JSON with comments) are left unchanged.
 * @see https://github.com/Snesnopic/chisel/wiki/JsonProcessor
 */
class JsonProcessor : public IProcessor {
public:
    // --- self-description ---

    [[nodiscard]] std::string_view get_name() const noexcept override {
        return "JsonProcessor";
    }

    [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
        static constexpr std::array<std::string_view, 1> mimes = {
            "application/json"
        };
        return {mimes.data(), mimes.size()};
    }

    [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
        static constexpr std::array<std::string_view, 1> exts = {
            ".json"
        };
        return {exts.data(), exts.size()};
    }

    [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
    return FileCategory::Document;
    }

    // --- capabilities ---

    [[nodiscard]] bool can_recompress() const noexcept override { return true; }
    [[nodiscard]] bool can_extract_contents() const noexcept override { return false; }

    // --- operations ---

    /// @brief Minifies strict JSON via yyjson (YYJSON_READ_NUMBER_AS_RAW), leaving non-strict files unchanged.
    void recompress(const std::filesystem::path& input_path,
                    const std::filesystem::path& output_path, const ProcessingOptions &options) override;

    // --- integrity check ---

    /// @brief Compares raw bytes first, else parses both with yyjson (raw numbers) and compares minified output.
    [[nodiscard]] bool raw_equal(const std::filesystem::path& a,
                                 const std::filesystem::path& b) const override;
};

} // namespace chisel

#endif // CHISEL_JSON_PROCESSOR_HPP
