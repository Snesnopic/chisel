//
// Created by Giuseppe Francione on 17/11/25.
//

/**
 * @file audio_metadata_util.hpp
 * @brief Cover art extraction/reinsertion, foreign ID3v2 preservation, and Ogg/MPEG tag utilities.
 */

#ifndef CHISEL_AUDIO_METADATA_UTIL_HPP
#define CHISEL_AUDIO_METADATA_UTIL_HPP

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <any>
#include <optional>
#include "processor.hpp"
#include "file_type.hpp"

namespace chisel {

/**
 * @brief Format-agnostic cover art or Matroska attachment record passed across extraction and rebuild.
 *
 * This struct is the single source of truth across the pipeline:
 * - Extractors populate it from container-specific tags/blocks.
 * - Image optimizers modify temp_file_path contents.
 * - Rebuilders read from it and reconstruct container-specific cover entries.
 *
 * Notes:
 * - width/height/depth/colors are calculated at reinsertion time from the final image
 * when required by formats like FLAC/OGG (METADATA_BLOCK_PICTURE).
 * - picture_type is a semantic role (front/back/leaflet...), normalized to int.
 * Map container-specific enums (FLAC::Picture::Type, ID3v2 APIC type, etc.) to this field.
 * - format_specific can carry container-specific details when needed
 * (e.g., MP4::CoverArt::Format, APE custom tag keys).
 */
struct AudioCoverInfo {
    // container-specific extras (optional, type-erased)
    std::any format_specific;  // e.g., MP4::CoverArt::Format, custom APE tag info

    // path to the extracted/optimized image
    std::filesystem::path temp_file_path;

    // image identity
    std::string mime_type;     // e.g., "image/jpeg", "image/png"
    std::string description;   // e.g., "Front cover"

    // semantic role (normalized)
    int picture_type = 0;      // map container-specific types to an agreed integer domain

    // flac picture fields as read, recomputed at reinsertion when the image can be read
    int width = 0;             // pixels
    int height = 0;            // pixels
    int depth = 0;             // bits per pixel/channel configuration
    int colors = 0;            // optional; rarely used
};

/**
 * @brief Which Matroska attachment an extracted file came from (AudioCoverInfo::format_specific).
 */
struct MatroskaAttachment {
    unsigned long long uid = 0;
    std::string file_name;
    std::string media_type;
};

/**
 * @brief Ordered list of AudioCoverInfo records extracted from one audio or Matroska file.
 *
 * Preserve order to guarantee identical reconstruction when required.
 */
struct AudioExtractionState {
    std::vector<AudioCoverInfo> extracted_covers;
};

/**
 * @brief TagLib and libFLAC helpers for cover art, Matroska attachments, and audio metadata blocks.
 *
 * Responsibilities:
 * - Extract: Read all embedded images from an audio container at input_path,
 * write them to temp_dir, and return normalized metadata in AudioExtractionState.
 * - Rebuild: Replace or update covers from state,
 * computing technical fields (width/height/depth/colors) on the fly when required.
 *
 * Supported containers are decided by implementation (TagLib-based detection + format-specific code).
 * Extend without changing the neutral metadata schema.
 */
class AudioMetadataUtil {
public:
    /**
     * @brief Extracts covers (or Matroska attachments) via TagLib into temp_dir, named by detected MIME.
     * @param input_path Path to the audio container file.
     * @param temp_dir Directory where extracted images will be written.
     * @return AudioExtractionState holding normalized metadata for all covers.
     */
    static AudioExtractionState extractCovers(const std::filesystem::path& input_path,
                                              const std::filesystem::path& temp_dir);

    /**
     * @brief Reinserts covers in place using libFLAC, raw Ogg/RIFF/AIFF edits, or TagLib by container.
     *
     * Implementations should:
     * - Replace or update existing covers (preserving FLAC/Ogg comment order and WAV/AIFF chunk order).
     * - Read final bytes from temp_file_path for each cover.
     * - Compute width/height/depth/colors from the final image when required (e.g., FLAC/OGG).
     * - Map picture_type and description back to container-specific fields.
     * - Use format_specific where necessary (e.g., MP4 JPEG/PNG selection).
     *
     * @param input_path Path to the audio container file to modify in place.
     * @param state Normalized metadata and paths to final images to embed.
     * @return true on success; false on failure.
     */
    static bool rebuildCovers(const std::filesystem::path& input_path,
                              const AudioExtractionState& state);

    /**
     * @brief Reads leading ID3v2 tags (plus zero padding) preceding a FLAC, APE, WavPack, or MPC header.
     *
     * Those formats don't define them: their decoders skip them, but encoders don't write them back and TagLib may
     * rewrite or drop them, so they are kept aside and put back as they are.
     * @param file Audio file.
     * @return The tags as stored, or an empty vector if the file doesn't start with ID3v2 tags followed by one of
     *         those formats.
     */
    static std::vector<uint8_t> foreignId3v2Tags(const std::filesystem::path& file);

    /**
     * @brief Strips text tags from Ogg Opus (fields) or MPEG (ID3v1, APE, non-APIC ID3v2) via TagLib.
     *
     * Opus keeps its vendor string and the pictures of its comment header; MPEG loses its ID3v1 and APE tags and
     * every ID3v2 frame but the pictures, the tag keeping its version. The audio stays as it is.
     * @param file Ogg Opus file (told by its OggS signature) or MPEG audio file.
     * @return false if the file couldn't be read or saved.
     */
    static bool removeTextTags(const std::filesystem::path& file);

    /**
     * @brief Reads raw Ogg FLAC header metadata packets (4-byte header included) except STREAMINFO.
     * @param file Ogg FLAC file, with the current or the pre-1.1.1 mapping.
     * @return Each block with its 4-byte header, in stream order, or std::nullopt if the stream can't be read.
     */
    static std::optional<std::vector<std::vector<uint8_t>>> oggFlacMetadata(const std::filesystem::path& file);

    /**
     * @brief Replaces encoder-written VORBIS_COMMENT and APPLICATION packets in an Ogg FLAC stream.
     *
     * The encoder must have written its VORBIS_COMMENT block and then an APPLICATION placeholder for each other
     * block: when @p blocks has no VORBIS_COMMENT, the encoder's stays. Each block keeps the last-block flag of the
     * one it replaces.
     * @param file Ogg FLAC file.
     * @param blocks Blocks with their 4-byte header, VORBIS_COMMENT first if there is one.
     * @return true on success.
     */
    static bool putOggFlacMetadata(const std::filesystem::path& file, const std::vector<std::vector<uint8_t>>& blocks);

    /**
     * @brief Rewrites @p dst atomically via a temp file as @p head plus @p src bytes starting at @p skip.
     * @param src Source file; it may be @p dst itself.
     * @param dst Destination file.
     * @param head Bytes to put in front, possibly none.
     * @param skip Leading bytes of @p src to leave out.
     */
    static void writeWithHead(const std::filesystem::path& src, const std::filesystem::path& dst,
                              std::span<const uint8_t> head, std::size_t skip);

    /**
     * @brief Shared prepare_extraction() that extracts cover art via extractCovers() into a temp dir.
     * @param input_path Path to the source audio file.
     * @param temp_dir_prefix Format-specific prefix for the temp dir (e.g. "wav-processor").
     * @param tag Logger tag for the calling processor.
     * @return ExtractedContent, or std::nullopt if no cover art was found.
     */
    static std::optional<ExtractedContent> prepareCoverExtraction(
        const std::filesystem::path& input_path,
        const std::string& temp_dir_prefix,
        std::string_view tag);

    /**
     * @brief Copies original to a temp file, reinserts covers, and restores any leading foreign ID3v2.
     * @param content The ExtractedContent produced by prepareCoverExtraction().
     * @param tag Logger tag for the calling processor.
     * @return Path to the finalized file, or an empty path on failure.
     */
    static std::filesystem::path finalizeCoverExtraction(
        const ExtractedContent& content,
        std::string_view tag);

    /**
     * @brief Copies @p input unchanged to @p output for copy-only or no-op recompress() fallback paths.
     * @param input Source file path.
     * @param output Destination file path.
     * @param tag Logger tag for the calling processor.
     */
    static void placeholderCopyRecompress(
        const std::filesystem::path& input,
        const std::filesystem::path& output,
        std::string_view tag);
};

} // namespace chisel

#endif // CHISEL_AUDIO_METADATA_UTIL_HPP
