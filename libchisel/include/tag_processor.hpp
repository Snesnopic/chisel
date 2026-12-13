//
// Created by Giuseppe Francione on 11/07/26.
//

/**
 * @file tag_processor.hpp
 * @brief Declares TagProcessor for cover-art extraction in audio containers.
 */

#ifndef CHISEL_TAG_PROCESSOR_HPP
#define CHISEL_TAG_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

    /**
     * @brief Extracts and reinserts embedded cover art in AIFF, DSDIFF, DSF, WAV, MPC, and TTA via TagLib.
     *
     * @details Covers AIFF, DSDIFF, DSF, WAV, Musepack, and TrueAudio. All of
     * these delegate to the same TagLib-based AudioMetadataUtil
     * extraction/reinsertion logic, which already dispatches internally by
     * the concrete TagLib::File subtype -- so one processor covering every
     * one of these formats is exactly as correct as maintaining six separate
     * near-identical classes, just with one shared integrity check instead
     * of six copies that never checked anything at all.
     *
     * MP4/M4A/MOV/3GP and ASF/WMA/WMV used to be covered here too; those
     * families now have their own Mp4Processor and AsfProcessor, which also
     * clean up the container structure instead of only handling cover art.
     * @see https://github.com/Snesnopic/chisel/wiki/TagProcessor
     */
    class TagProcessor final : public ContainerProcessor {
    public:
        // --- self-description ---
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "TagProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 14> kMimes = {
                // AIFF
                "audio/x-aiff", "audio/aiff",
                // DSDIFF
                "audio/dff", "audio/x-dff",
                // DSF
                "audio/dsf", "audio/x-dsf",
                // WAV
                "audio/wav", "audio/x-wav", "audio/vnd.wave", "audio/wave",
                // Musepack
                "audio/musepack", "audio/x-musepack",
                // TrueAudio
                "audio/tta", "audio/x-tta"
            };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 10> kExts = {
                ".aif", ".aiff", ".aifc",                                          // AIFF
                ".dff",                                                            // DSDIFF
                ".dsf",                                                            // DSF
                ".wav",                                                            // WAV
                ".mpc", ".mp+", ".mpp",                                            // Musepack
                ".tta"                                                             // TrueAudio
            };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
            return FileCategory::Audio;
        }

        // --- capabilities ---
        [[nodiscard]] bool can_extract_contents() const noexcept override { return true; }

        // --- operations ---

        /**
         * @brief Extracts embedded cover art images into a temporary directory via AudioMetadataUtil.
         * @param input_path Path to the source file.
         * @return ExtractedContent struct or nullopt if no cover art was found.
         */
        std::optional<ExtractedContent> prepare_extraction(
            const std::filesystem::path& input_path) override;

        /**
         * @brief Reinserts optimized cover art via AudioMetadataUtil while preserving foreign leading ID3v2 tags.
         * @param content The ExtractedContent struct.
         * @param options Processing options.
         * @return Path to the finalized file.
         */
        std::filesystem::path finalize_extraction(const ExtractedContent &content, const ProcessingOptions &options) override;

        // --- integrity check ---

        /**
         * @brief Returns true when a RIFF/WAV file carries a top-level C2PA chunk.
         */
        [[nodiscard]] bool is_signed(const std::filesystem::path& file_path) const override;
    };

} // namespace chisel

#endif // CHISEL_TAG_PROCESSOR_HPP
