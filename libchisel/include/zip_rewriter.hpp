//
// Created by Giuseppe Francione on 20/10/26.
//

/**
 * @file zip_rewriter.hpp
 * @brief Header-preserving ZIP/ZIP64 extraction, parallel Deflate rewriting, and verification.
 *
 * Only the entries' data, CRCs, sizes and offsets change on the way back: names as raw bytes,
 * flags, DOS times, extra fields, attributes, comments, prefixes and gaps are copied as they are.
 */
#ifndef CHISEL_ZIP_REWRITER_HPP
#define CHISEL_ZIP_REWRITER_HPP

#include "processor.hpp"
#include <cstdint>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace chisel {

struct ProcessingOptions;

/**
 * @brief Raw ZIP central/local headers, offsets, metadata, and extracted file path for one entry.
 */
struct ZipEntry {
    std::vector<std::uint8_t> central; ///< central directory record, with its name, extra field and comment
    std::vector<std::uint8_t> local;   ///< local header, with its name and extra field
    std::uint64_t local_at = 0;        ///< absolute offset of the local header
    std::uint64_t data_at = 0;         ///< absolute offset of the compressed data
    std::uint64_t compressed = 0;      ///< compressed size
    std::uint64_t size = 0;            ///< uncompressed size
    std::uint32_t crc = 0;
    std::uint16_t method = 0;
    std::uint16_t flags = 0;
    std::uint8_t descriptor = 0;       ///< bytes of the data descriptor after the data, 0 without one
    bool descriptor_signature = false;
    bool zip64_local = false;          ///< the local header carries its sizes in a zip64 extra field
    std::filesystem::path data;        ///< extracted content, empty for an entry copied as it is

    /// @brief Returns the byte offset immediately after the entry's data and optional data descriptor.
    [[nodiscard]] std::uint64_t end() const { return data_at + compressed + descriptor; }
};

/**
 * @brief Complete parsed ZIP/ZIP64 layout, entry records, physical order, and directory offsets.
 */
struct ZipManifest {
    std::filesystem::path source;
    std::vector<ZipEntry> entries;   ///< central directory order
    std::vector<std::size_t> order;  ///< entries in the order their data lies in the file
    std::uint64_t base = 0;          ///< what the stored offsets count from
    std::uint64_t cd_at = 0;         ///< absolute offset of the central directory
    std::uint64_t cd_size = 0;
    std::uint64_t zip64_end_at = 0;  ///< absolute offset of the zip64 end record, 0 without one
    std::uint64_t end_at = 0;        ///< absolute offset of the end of central directory record
    std::uint64_t archive_end = 0;   ///< end of the archive comment; anything after it is trailing data
    std::uint64_t file_size = 0;
};

/**
 * @brief Options controlling stored-entry deflating and trailing-data preservation in ZIP writes.
 */
struct ZipWriteOptions {
    bool deflate_stored = false; ///< stored entries may be deflated, except a leading "mimetype"
    bool keep_trailing = true;   ///< copy what follows the end of central directory record
};

/**
 * @brief Parses ZIP/ZIP64 headers and extracts unencrypted stored/deflated regular files with valid CRC.
 *
 * Directories, symlinks, encrypted entries, methods other than stored and deflate, and entries
 * whose data doesn't match their CRC are not extracted and go back as they are.
 * @return std::nullopt when the file isn't a zip this can rewrite exactly (e.g. split archives).
 */
std::optional<ZipManifest> read_zip_manifest(const std::filesystem::path& input, const std::filesystem::path& dest_dir,
                                             std::string_view tag);

/// @brief Returns extracted regular-file paths in physical file order for processing.
std::vector<std::filesystem::path> zip_manifest_files(const ZipManifest& manifest);

/**
 * @brief Rewrites a ZIP in 256 MiB batches using zlib-9, libdeflate-12, and Zopfli, keeping alignment.
 *
 * Deflated entries try zlib level 9 first; if that reaches <=90% of input size, libdeflate level 12
 * and Zopfli also run in parallel, keeping the smallest (or original bytes when content is unchanged).
 * @return False when it can't be written; a partial output is removed.
 */
bool write_zip_manifest(const ZipManifest& manifest, const std::filesystem::path& output,
                        const ProcessingOptions& options, const ZipWriteOptions& write_options, std::string_view tag);

/**
 * @brief Verifies a rewritten ZIP's headers, alignment, entry bytes/CRCs, order, and libarchive read.
 * @return Empty when every header matches but for the rewritten fields, every entry copied as it was is
 * byte for byte the same, every rewritten one inflates to its file, and libarchive reads it all; otherwise
 * the first difference.
 */
std::string compare_zip_manifest(const std::filesystem::path& rebuilt, const ZipManifest& manifest);

/**
 * @brief A zip whose source libarchive can't read: what is copied from it as it is can't pass the rebuild check.
 */
class DamagedZip final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

/**
 * @brief Calls write_zip_manifest() then compare_zip_manifest(), removing @p output on any failure.
 * @throws DamagedZip when the rebuilt zip fails its check and libarchive can't read the source either.
 * @throws std::runtime_error when either fails otherwise, with output removed.
 */
void rewrite_zip(const ZipManifest& manifest, const std::filesystem::path& output, const ProcessingOptions& options,
                 const ZipWriteOptions& write_options, std::string_view tag);

/**
 * @brief Extracts the parts of a zip package (ODF, OOXML) into a temp folder named after @p prefix ("docx_").
 * @return std::nullopt, with a Warning and nothing left behind, when the zip's layout can't be read.
 */
std::optional<ExtractedContent> extract_zip_package(const std::filesystem::path& input, const std::string& prefix,
                                                    std::string_view tag);

/**
 * @brief Writes a package from extract_zip_package() back with its parts' current content, removing its temp folder.
 * @return The rebuilt file, or an empty path, with a Warning, when the zip turns out damaged.
 */
std::filesystem::path rebuild_zip_package(const ExtractedContent& content, const ProcessingOptions& options,
                                          const ZipWriteOptions& write_options, std::string_view tag);

} // namespace chisel

#endif // CHISEL_ZIP_REWRITER_HPP
