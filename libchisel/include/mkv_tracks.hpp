//
// Created by Giuseppe Francione on 21/10/26.
//

/**
 * @file mkv_tracks.hpp
 * @brief Independent EBML/Matroska track, frame digest, and SeekHead/Cues index verifier.
 *
 * Kept independent of the libraries that rewrite Matroska files, so that it can tell whether a rewrite
 * kept every frame of every track.
 */
#ifndef CHISEL_MKV_TRACKS_HPP
#define CHISEL_MKV_TRACKS_HPP

#include <filesystem>
#include <string>

namespace chisel {

/// @brief Outcome of compare_mkv_tracks(): whether source parsed and the first difference found.
struct MkvTrackComparison {
    bool source_read = false;  ///< false when the source itself couldn't be read, so nothing was compared
    std::string difference;    ///< empty when every track holds the same frames
};

/**
 * @brief Compares Matroska tracks by CRC32/Adler32 frame digests, timestamps, side data, and result SeekHead/Cues.
 *
 * A FLAC, ALAC or MP3 track may hold different frames, as many as the source's, when they decode to the same audio,
 * and an AAC one when each frame holds the same spectrum.
 */
MkvTrackComparison compare_mkv_tracks(const std::filesystem::path& source, const std::filesystem::path& result);

} // namespace chisel

#endif // CHISEL_MKV_TRACKS_HPP
