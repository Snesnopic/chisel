//
// Created by Giuseppe Francione on 24/12/26.
//

/**
 * @file video_processor.hpp
 * @brief Processor for MPEG transport streams and raw H.264 and HEVC streams.
 */

#ifndef CHISEL_VIDEO_PROCESSOR_HPP
#define CHISEL_VIDEO_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Takes null packets out of transport streams and filler out of raw H.264 and HEVC streams, and recodes raw CAVLC streams with CABAC.
     */
    class VideoProcessor final : public IProcessor {
    public:
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "VideoProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 3> kMimes = { "video/mp2t", "video/h264", "video/h265" };
            return {kMimes.data(), kMimes.size()};
        }

        /// @brief .ts isn't among them: most files called that are TypeScript, so transport streams are told by their content.
        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 7> kExts = { ".m2t", ".h264", ".264", ".avc", ".h265", ".265", ".hevc" };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
            return FileCategory::Video;
        }

        [[nodiscard]] bool can_recompress() const noexcept override { return true; }
        [[nodiscard]] bool can_extract_contents() const noexcept override { return false; }

        /// @brief Writes the stream without what no decoder uses.
        void recompress(const std::filesystem::path& input_path,
                        const std::filesystem::path& output_path, const ProcessingOptions& options) override;

        /// @brief Compares every packet or NAL unit but those that carry nothing, and the symbols of recoded slices.
        [[nodiscard]] bool raw_equal(const std::filesystem::path& a, const std::filesystem::path& b) const override;
    };

} // namespace chisel

#endif // CHISEL_VIDEO_PROCESSOR_HPP
