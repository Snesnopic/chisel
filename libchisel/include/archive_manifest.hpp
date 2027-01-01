//
// Created by Giuseppe Francione on 23/09/26.
//

/**
 * @file archive_manifest.hpp
 * @brief Libarchive manifest extraction, rebuilding, signature detection, and read-back verification.
 */

#ifndef CHISEL_ARCHIVE_MANIFEST_HPP
#define CHISEL_ARCHIVE_MANIFEST_HPP

#include "file_utils.hpp"
#include <filesystem>
#include <string>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

struct archive;
struct archive_entry;

namespace chisel {

/**
 * @brief An archive whose source turned out damaged while it was rewritten: it stays as it is.
 */
class DamagedArchive final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

/**
 * @brief One libarchive entry header with its extracted regular-file path and ZIP store flag.
 */
struct ArchiveItem {
    std::shared_ptr<archive_entry> entry; ///< original header: name, type, times, mode, owner, links
    std::filesystem::path data;           ///< extracted content of a regular entry, empty for entries without data
};

/**
 * @brief Ordered list of archive entries and the detected libarchive format code.
 */
struct ArchiveManifest {
    std::vector<ArchiveItem> items;
    int format = 0; ///< libarchive format code of the source, e.g. ARCHIVE_FORMAT_AR_GNU
};

/**
 * @brief Extracts regular non-hardlink entries via libarchive into dest_dir and records all headers.
 *
 * Symlinks, hardlinks, directories and special files are only recorded, never created on disk.
 * Entries whose path is unsafe or collides with an earlier one (e.g. differing only by case on
 * a case-insensitive filesystem) are extracted to a folder of their own.
 * @return The manifest, or std::nullopt if the archive can't be read completely.
 */
std::optional<ArchiveManifest> read_archive_manifest(const std::filesystem::path& input,
                                                     const std::filesystem::path& dest_dir,
                                                     std::string_view tag);

/**
 * @brief Returns archive_error_string(a), or "no reason given" when libarchive sets none.
 */
std::string archive_error(archive* a);

/**
 * @brief Resolves a safe extraction path under dest_dir, falling back to `.chisel-<n>/entry<ext>`.
 */
std::filesystem::path entry_extraction_path(std::string name, const std::filesystem::path& dest_dir,
                                            std::size_t index);

/**
 * @brief Gives each entry of an archive a path of its own under a folder without touching the disk, so that
 * the files can then be created in any order and on several threads.
 */
class ExtractionPaths {
public:
    explicit ExtractionPaths(std::filesystem::path dest_dir) : dest_dir_(std::move(dest_dir)) {}

    /**
     * @brief Returns the path for the next entry, or an empty one if its name is unsafe or already taken.
     */
    std::filesystem::path next(std::string name);

    /**
     * @brief Creates the folders of the paths given so far, on several threads.
     */
    void create_folders() const;

private:
    std::filesystem::path dest_dir_;
    std::unordered_map<std::string, bool> taken_;             ///< Names under dest_dir_, and whether each is a folder
    std::vector<std::vector<std::filesystem::path>> folders_; ///< Folders to create, by depth
};

/**
 * @brief Creates the file an entry is extracted to.
 *
 * Two names ExtractionPaths tells apart can be one to the file system (accents, short names): the entry that
 * comes second, like one without a path, goes to a new `.chisel-<n>/entry<ext>`.
 * @param path Its path from ExtractionPaths, replaced if the entry goes elsewhere.
 * @return nullptr if no file can be created.
 */
unique_FILE create_entry_file(std::filesystem::path& path, const std::string& name,
                              const std::filesystem::path& dest_dir, std::size_t index);

/// @brief Returns paths of all regular entries extracted to disk in manifest order.
std::vector<std::filesystem::path> manifest_files(const ArchiveManifest& manifest);

/**
 * @brief Checks a ZIP for an APK v2+ signing block or package signature entries via libarchive.
 *
 * Detects signed JAR/APK/XPI entries, the APK Signature Scheme v2+ block, and the signature
 * parts of APPX/MSIX, NuGet, OPC (OOXML, XPS, VSIX), ODF, EPUB and iOS app packages.
 */
bool archive_is_signed(const std::filesystem::path& input);

/**
 * @brief Re-reads a rebuilt archive via libarchive and compares entry headers and bytes with manifest.
 * @return Empty when every entry has the manifest's name, type, link and current data, in the order libarchive writes;
 * otherwise the first difference.
 */
std::string compare_archive_manifest(const std::filesystem::path& rebuilt, const ArchiveManifest& manifest);

/**
 * @brief Writes manifest entries to a libarchive writer, keeping store/deflate and bare ZIP mimetype.
 * @param a A writer already set to the output format and opened.
 */
bool write_archive_manifest(archive* a, const ArchiveManifest& manifest, std::string_view tag);

} // namespace chisel

#endif // CHISEL_ARCHIVE_MANIFEST_HPP
