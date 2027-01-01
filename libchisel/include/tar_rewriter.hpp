//
// Created by Giuseppe Francione on 01/01/27.
//

/**
 * @file tar_rewriter.hpp
 * @brief Header-preserving tar extraction, rewriting, and verification.
 *
 * Only the data of recompressed files, their sizes (the pax "size" record included) and the header checksums change:
 * every other byte of the headers, pax keys and entry types chisel doesn't know included, is copied as it is.
 */
#ifndef CHISEL_TAR_REWRITER_HPP
#define CHISEL_TAR_REWRITER_HPP

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace chisel {

/**
 * @brief One tar entry: the headers that describe it, its data, and its extracted file if it has one.
 */
struct TarEntry {
    std::uint64_t at = 0;       ///< offset of its first header, a pax or GNU long name one included
    std::uint64_t data_at = 0;  ///< offset of its data, right after its own header
    std::uint64_t size = 0;     ///< stored size of its data, without padding
    std::string name;           ///< name as stored
    bool extractable = false;   ///< a plain file whose headers allow another size
    std::filesystem::path data; ///< extracted content, empty for an entry copied as it is

    /// @brief Returns the offset after the data and its padding to a whole block.
    [[nodiscard]] std::uint64_t end() const { return data_at + (size + 511) / 512 * 512; }
};

/**
 * @brief Layout of the first archive of a tar file and of what follows it.
 */
struct TarManifest {
    std::filesystem::path source;
    std::vector<TarEntry> entries;
    std::uint64_t end_at = 0; ///< end of the last entry
    std::uint64_t tail = 0;   ///< bytes to copy from there: two zero blocks, or everything when it isn't all zeros
};

/**
 * @brief Reads a tar's layout and extracts its plain files, on several threads.
 *
 * Links, devices, sparse files, files whose headers hold a checksum of their content and unknown types are not
 * extracted and go back as they are.
 * @param why Set to the reason when the tar can't be rewritten exactly.
 * @return std::nullopt for a damaged, multi-volume or ambiguous tar, or an image that lists its files by hash.
 */
std::optional<TarManifest> read_tar_manifest(const std::filesystem::path& input, const std::filesystem::path& dest_dir,
                                             std::string& why);

/// @brief Returns the extracted files in archive order.
std::vector<std::filesystem::path> tar_manifest_files(const TarManifest& manifest);

/**
 * @brief Writes the tar with the extracted files' current content, then reads it back, also with libarchive.
 * @return False, without an output, when nothing in the tar got smaller.
 * @throws DamagedArchive when libarchive can't read the source either.
 * @throws std::runtime_error when the result can't be written or differs; no output is left in either case.
 */
bool rewrite_tar(const TarManifest& manifest, const std::filesystem::path& output);

/// @brief Whether @p data starts with a tar header whose checksum is right.
bool starts_with_tar_header(std::span<const std::uint8_t> data);

} // namespace chisel

#endif // CHISEL_TAR_REWRITER_HPP
