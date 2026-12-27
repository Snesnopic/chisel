//
// Created by Giuseppe Francione on 26/03/26.
//

/**
 * @file swf_processor.hpp
 * @brief Declares SwfProcessor for Flash SWF files.
 */

#ifndef CHISEL_SWF_PROCESSOR_HPP
#define CHISEL_SWF_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Takes out the images and binary data of a movie and compresses it again around them.
     * @details A movie compressed with LZMA (ZWS) stays so and the others get zlib (CWS), except an uncompressed one
     *          (FWS) of a version before 6, which players don't take compressed. JPEGs keep their kind of scans, MP3
     *          sounds are repacked without giving up their constant bitrate, and the zlib streams of bitmaps and alpha
     *          channels are compressed again too. A damaged movie is left as it is.
     * @see https://github.com/Snesnopic/chisel/wiki/SwfProcessor
     */
    class SwfProcessor final : public ContainerProcessor {
    public:
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "SwfProcessor";
        }
        [[nodiscard]] std::string_view zopfli_format() const noexcept override { return "swf"; }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 1> kMimes = {
                "application/x-shockwave-flash"
            };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 1> kExts = { ".swf" };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
            return FileCategory::Video;
        }

        [[nodiscard]] bool can_extract_contents() const noexcept override { return true; }
        /// a file may stay as it was in the movie, such as an image that has its tables elsewhere
        [[nodiscard]] bool checks_own_rebuild() const noexcept override { return true; }

        /// @brief Writes the images and binary data of the movie's tags to files; nullopt when it's damaged.
        [[nodiscard]] std::optional<ExtractedContent> prepare_extraction(const std::filesystem::path& input_path) override;

        /// @brief Rebuilds the movie with the files that got smaller and compresses it; reads it back before returning.
        [[nodiscard]] std::filesystem::path finalize_extraction(const ExtractedContent& content, const ProcessingOptions& options) override;
    };

} // namespace chisel

#endif // CHISEL_SWF_PROCESSOR_HPP