//
// Created by Giuseppe Francione on 01/01/27.
//

/**
 * @file sevenzip_rewriter.hpp
 * @brief Extraction, recompression and verification of 7z files whose list of files stays byte for byte the same.
 */
#ifndef CHISEL_SEVENZIP_REWRITER_HPP
#define CHISEL_SEVENZIP_REWRITER_HPP

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace chisel {

namespace sevenzip {
struct Header;
}

/**
 * @brief The content of one file of a 7z.
 */
struct SevenZipStream {
    std::uint64_t size = 0;     ///< size in the source
    std::uint32_t crc = 0;      ///< CRC-32 in the source
    std::filesystem::path data; ///< extracted content
    bool processable = false;   ///< a plain file, not the target of a link or a reparse point
};

/**
 * @brief Header of a 7z and its extracted files.
 */
struct SevenZipManifest {
    std::filesystem::path source;
    std::shared_ptr<const sevenzip::Header> header;
    std::vector<SevenZipStream> streams; ///< in the order of the header
};

/**
 * @brief Extracts a 7z with libarchive and checks every file's CRC.
 * @param why Set to the reason when the archive can't be rewritten exactly.
 * @return std::nullopt for a damaged, encrypted, split or self-extracting archive, one without data, or one using a
 * method or a header chisel doesn't know.
 */
std::optional<SevenZipManifest> read_sevenzip_manifest(const std::filesystem::path& input, const std::filesystem::path& dest_dir,
                                                       std::string& why);

/// @brief Returns the extracted plain files in archive order.
std::vector<std::filesystem::path> sevenzip_manifest_files(const SevenZipManifest& manifest);

/**
 * @brief Writes the archive with the extracted files' current content, then reads it back, also with libarchive.
 *
 * Tries one block for everything, the original blocks and blocks of files of a kind, each with LZMA2 alone, with the
 * filter that suits it, with BCJ2 for x86 code and with PPMd for text, and keeps the smallest combination. A block that
 * was smaller in the source is copied from it.
 * @throws std::runtime_error when the result can't be written or differs; no output is left then.
 */
void rewrite_sevenzip(const SevenZipManifest& manifest, const std::filesystem::path& output, std::string_view tag);

} // namespace chisel

#endif // CHISEL_SEVENZIP_REWRITER_HPP
