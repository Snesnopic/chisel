//
// Created by Giuseppe Francione on 20/10/25.
//

#include "../../include/archive_processor.hpp"
#include "../../include/archive_manifest.hpp"
#include "../../include/zip_rewriter.hpp"
#include "../../include/logger.hpp"
#include "../../include/thread_pool.hpp"
#include "../../include/mime_detector.hpp"
#include "../../include/file_type.hpp"
#include "../../include/random_utils.hpp"
#include <archive.h>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <optional>
#include <system_error>
#include "file_utils.hpp"
#include "../utils/iso_image.hpp"

namespace chisel {

namespace fs = std::filesystem;


// --- format detection ---

/**
 * @brief Detects the container format of a file.
 * @param path The path to the file.
 * @return The detected ContainerFormat, or Unknown if not identified.
 */
static ContainerFormat detect_format(const fs::path& path) {
    const std::string mime = MimeDetector::detect(path);
    if (!mime.empty()) {
        const auto it = mime_to_format.find(mime);
        if (it != mime_to_format.end()) return it->second;
    }

    std::string ext = to_lower_copy(path.extension().string());
    if (!ext.empty() && ext.front() == '.') ext.erase(0, 1);
    if (!ext.empty()) {
        if (const auto parsed = parse_container_format(ext)) {
            return *parsed;
        }
    }
    return ContainerFormat::Unknown;
}

// --- rainmeter skin footer ---

// .rmskin packages end with the size of the zip before them, a flags byte and "RMSKIN\0"
static constexpr std::size_t kRmskinFooterSize = 16;

static std::optional<char> read_rmskin_flags(const fs::path& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    const auto size = in ? static_cast<std::uint64_t>(in.tellg()) : 0;
    std::array<char, kRmskinFooterSize> footer{};
    if (size < footer.size()) return std::nullopt;
    in.seekg(static_cast<std::streamoff>(size - footer.size()));
    if (!in.read(footer.data(), footer.size()) || std::memcmp(footer.data() + 9, "RMSKIN", 7) != 0 ||
        read_le64(reinterpret_cast<const uint8_t*>(footer.data())) != size - footer.size()) {
        return std::nullopt;
    }
    return footer[8];
}

static bool append_rmskin_footer(const fs::path& path, const char flags) {
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec) return false;
    std::array<char, kRmskinFooterSize> footer{};
    write_le64(reinterpret_cast<uint8_t*>(footer.data()), size);
    footer[8] = flags;
    std::memcpy(footer.data() + 9, "RMSKIN", 7);
    std::ofstream out(path, std::ios::binary | std::ios::app);
    out.write(footer.data(), footer.size());
    out.close();
    return !out.fail();
}

// --- static libraries ---

// an ar file with a symbol index or long names: libarchive drops both without a word, and linkers need them
static bool is_static_library(const fs::path& path) {
    constexpr std::size_t kHeader = 60;
    std::array<char, 8 + kHeader + 9> start{};
    std::ifstream in(path, std::ios::binary);
    in.read(start.data(), start.size());
    const std::string_view name(start.data() + 8, 16), after(start.data() + 8 + kHeader, 9);
    return name.starts_with('/') || name.starts_with("__.SYMDEF") || (name.starts_with("#1/") && after == "__.SYMDEF");
}

// the formats rebuilt as zips
static bool writes_as_zip(const ContainerFormat fmt) {
    switch (fmt) {
        case ContainerFormat::Epub:
        case ContainerFormat::Zip:
        case ContainerFormat::Cbz:
        case ContainerFormat::Jar:
        case ContainerFormat::Xpi:
        case ContainerFormat::Ora:
        case ContainerFormat::Dwfx:
        case ContainerFormat::Xps:
        case ContainerFormat::Apk:
            return true;
        default:
            return false;
    }
}

// --- libarchive create ---

// same tar variant as the source, so e.g. pax subsecond times survive
static int set_tar_format(archive* a, const int source_format) {
    if (source_format == ARCHIVE_FORMAT_TAR_USTAR || source_format == ARCHIVE_FORMAT_TAR_PAX_INTERCHANGE ||
        source_format == ARCHIVE_FORMAT_TAR_GNUTAR) {
        return archive_write_set_format(a, source_format);
    }
    return archive_write_set_format_pax_restricted(a);
}

static int set_cpio_format(archive* a, const int source_format) {
    switch (source_format) {
        case ARCHIVE_FORMAT_CPIO_POSIX:
        case ARCHIVE_FORMAT_CPIO_BIN_LE:
        case ARCHIVE_FORMAT_CPIO_SVR4_NOCRC:
        case ARCHIVE_FORMAT_CPIO_PWB:
            return archive_write_set_format(a, source_format);
        default:
            return archive_write_set_format_cpio(a);
    }
}

/**
 * @brief Rebuilds an archive from its manifest using libarchive.
 * @param manifest The entries read by prepare_extraction, with their current data.
 * @param out_path The path to the output archive file.
 * @param fmt The target container format for the new archive.
 * @param iso The kinds of names a disc image gets.
 * @return True on successful creation, false otherwise.
 */
static bool create_with_libarchive(const ArchiveManifest& manifest, const fs::path& out_path, ContainerFormat fmt, const IsoImage& iso) {
    const std::unique_ptr<archive, decltype(&archive_write_free)> owner(archive_write_new(), archive_write_free);
    archive* a = owner.get();
    if (!a) return false;

    int r = ARCHIVE_OK;

    // zips never come here: rewrite_zip writes them
    switch (fmt) {
        case ContainerFormat::Tar:
        case ContainerFormat::Cbt:
            r = set_tar_format(a, manifest.format);
            break;
        case ContainerFormat::GZip:
            r = set_tar_format(a, manifest.format);
            if (r == ARCHIVE_OK) {
                r = archive_write_add_filter_gzip(a);
                if (r == ARCHIVE_OK) {
                    archive_write_set_filter_option(a, "gzip", "compression-level", "9");
                }
            }
            break;
        case ContainerFormat::BZip2:
            r = set_tar_format(a, manifest.format);
            if (r == ARCHIVE_OK) {
                r = archive_write_add_filter_bzip2(a);
                if (r == ARCHIVE_OK) {
                    archive_write_set_filter_option(a, "bzip2", "compression-level", "9");
                }
            }
            break;
        case ContainerFormat::Xz:
            r = set_tar_format(a, manifest.format);
            if (r == ARCHIVE_OK) {
                r = archive_write_add_filter_xz(a);
                if (r == ARCHIVE_OK) {
                    archive_write_set_filter_option(a, "xz", "compression-level", "9");
                }
            }
            break;
        case ContainerFormat::Zstd:
            r = set_tar_format(a, manifest.format);
            if (r == ARCHIVE_OK) {
                r = archive_write_add_filter_zstd(a);
                if (r == ARCHIVE_OK) {
                    archive_write_set_filter_option(a, "zstd", "compression-level", "22");
                }
            }
            break;

        case ContainerFormat::SevenZip:
            r = archive_write_set_format_7zip(a);
            if (r == ARCHIVE_OK) {
                archive_write_set_format_option(a, "7zip", "compression", "LZMA2");
                archive_write_set_format_option(a, "7zip", "compression-level", "9");
            }
            break;

        case ContainerFormat::Iso:
            r = archive_write_set_format_iso9660(a);
            if (r == ARCHIVE_OK) {
                // the same kinds of names as the source, whose plain ones may be all it has
                archive_write_set_format_option(a, "iso9660", "joliet", iso.joliet ? "long" : nullptr);
                archive_write_set_format_option(a, "iso9660", "rockridge", manifest.format == ARCHIVE_FORMAT_ISO9660_ROCKRIDGE ? "1" : nullptr);
                archive_write_set_format_option(a, "iso9660", "iso-level", iso.dos_names ? "1" : "3");
                archive_write_set_format_option(a, "iso9660", "pad", "0");
            }
            break;

        case ContainerFormat::Cpio:
            r = set_cpio_format(a, manifest.format);
            break;

        case ContainerFormat::Ar:
            // GNU/SysV ar (e.g. .deb, GNU static libraries) keeps its own variant
            r = manifest.format == ARCHIVE_FORMAT_AR_GNU ? archive_write_set_format_ar_svr4(a)
                                                         : archive_write_set_format_ar_bsd(a);
            break;
        default:
            Logger::log(LogLevel::Error, "Unsupported output format for writing: " + container_format_to_string(fmt), "ArchiveProcessor");
            return false;
    }
    if (r == ARCHIVE_WARN) {
        Logger::log(LogLevel::Warning, std::string("LIBARCHIVE WARN: ") + archive_error(a), "ArchiveProcessor");
    }
    if (r != ARCHIVE_OK && r != ARCHIVE_WARN) {
        Logger::log(LogLevel::Error, "Setting format/filter failed: " + archive_error(a), "ArchiveProcessor");
        return false;
    }

    #ifdef _WIN32
        r = archive_write_open_filename_w(a, out_path.wstring().c_str());
    #else
        r = archive_write_open_filename(a, out_path.string().c_str());
    #endif
    if (r == ARCHIVE_WARN) {
        Logger::log(LogLevel::Warning, std::string("LIBARCHIVE WARN: ") + archive_error(a), "ArchiveProcessor");
    }
    if (r != ARCHIVE_OK && r != ARCHIVE_WARN) {
        Logger::log(LogLevel::Error, "Archive_write_open_filename: " + archive_error(a), "ArchiveProcessor");
        return false;
    }

    const bool written = write_archive_manifest(a, manifest, "ArchiveProcessor");
    if (archive_write_close(a) != ARCHIVE_OK) {
        Logger::log(LogLevel::Error, "Archive_write_close: " + archive_error(a), "ArchiveProcessor");
        return false;
    }
    return written;
}

// --- IProcessor implementation ---

static std::optional<ExtractedContent> extract(ExtractedContent content, const std::string_view tag) {
    const fs::path& input_path = content.original_path;

    // Detect format
    content.format = detect_format(input_path);

    if (!can_read_format(content.format)) {
        Logger::log(LogLevel::Warning, "Unreadable or unrecognized format: " + input_path.filename().string(), tag);
        cleanup_temp_dir(content.temp_dir, tag);
        return std::nullopt;
    }

    // zips are rewritten with their headers as they were, which libarchive's writer can't do
    if (writes_as_zip(content.format)) {
        if (auto zip = read_zip_manifest(input_path, content.temp_dir, tag)) {
            content.extracted_files = zip_manifest_files(*zip);
            content.extras = std::move(*zip);
            Logger::log(LogLevel::Info, "Extracted files: " + std::to_string(content.extracted_files.size()), tag);
            return content;
        }
        // libarchive would rebuild it from whatever entries it finds, leaving the rest out
        Logger::log(LogLevel::Warning, "Zip layout chisel can't read (damaged, split or holding records it doesn't handle), "
                                       "left as is: " + input_path.string(), tag);
        cleanup_temp_dir(content.temp_dir, tag);
        return std::nullopt;
    }

    if (content.format == ContainerFormat::Ar && is_static_library(input_path)) {
        Logger::log(LogLevel::Info, "Static library, left as is: " + input_path.string(), tag);
        cleanup_temp_dir(content.temp_dir, tag);
        return std::nullopt;
    }

    if (content.format == ContainerFormat::Iso) {
        if (const auto iso = inspect_iso(input_path); !iso.obstacle.empty()) {
            Logger::log(LogLevel::Info, "Disc image with " + iso.obstacle + ", left as is: " + input_path.string(), tag);
            cleanup_temp_dir(content.temp_dir, tag);
            return std::nullopt;
        }
    }

    auto manifest = read_archive_manifest(input_path, content.temp_dir, tag);
    if (!manifest) {
        Logger::log(LogLevel::Warning, "Extraction failed, left as it is: " + input_path.filename().string(), tag);
        cleanup_temp_dir(content.temp_dir, tag);
        return std::nullopt;
    }

    // nested archives need no special case, the executor re-detects every extracted file
    content.extracted_files = manifest_files(*manifest);
    content.extras = std::move(*manifest);

    Logger::log(
        LogLevel::Info,
        "Extracted files: " + std::to_string(content.extracted_files.size()),
        tag
    );

    Logger::log(LogLevel::Debug, "Exiting prepare_extraction for " + input_path.string(), tag);
    return content;
}

std::optional<ExtractedContent> ArchiveProcessor::prepare_extraction(const std::filesystem::path& input_path) {
    Logger::log(LogLevel::Debug, "Entering prepare_extraction for " + input_path.string(), get_name());

    ExtractedContent content;
    content.original_path = input_path;
    content.temp_dir = chisel::make_temp_dir_for(input_path, "archive");
    try {
        return extract(content, get_name());
    } catch (const Interrupted&) {
        cleanup_temp_dir(content.temp_dir, get_name());
        throw;
    }
}

std::filesystem::path ArchiveProcessor::finalize_extraction(const ExtractedContent& content, const ProcessingOptions &options) {
    Logger::log(LogLevel::Debug, "Entering finalize_extraction for " + content.original_path.string(), get_name());

    const auto out_fmt = content.format;
    const fs::path src_path(content.original_path);
    const std::string out_ext = "." + container_format_to_string(out_fmt);

    const fs::path tmp_archive = fs::temp_directory_path() / temp_name(src_path, "_tmp", out_ext);

    if (const auto* zip = std::any_cast<ZipManifest>(&content.extras)) {
        const auto flags = read_rmskin_flags(src_path);
        try {
            // a .rmskin footer counts the zip's bytes, so it is written anew rather than copied
            rewrite_zip(*zip, tmp_archive, options, {.keep_trailing = !flags}, get_name());
        } catch (const DamagedZip& e) {
            // nothing to write back: the original stays
            Logger::log(LogLevel::Warning, "Damaged zip (" + std::string(e.what()) + "), left as is: " +
                        content.original_path.string(), get_name());
            fs::remove_all(content.temp_dir);
            return {};
        } catch (const std::exception&) {
            fs::remove_all(content.temp_dir);
            throw;
        }
        std::error_code ec;
        if (flags && !append_rmskin_footer(tmp_archive, *flags)) {
            fs::remove_all(content.temp_dir);
            fs::remove(tmp_archive, ec);
            throw std::runtime_error("ArchiveProcessor: rmskin footer not written");
        }
        chisel::cleanup_temp_dir(content.temp_dir, get_name());
        Logger::log(LogLevel::Debug, "Exiting finalize_extraction for " + tmp_archive.string(), get_name());
        return tmp_archive;
    }

    const auto* manifest = std::any_cast<ArchiveManifest>(&content.extras);
    bool created = false;
    try {
        const bool iso = out_fmt == ContainerFormat::Iso;
        created = manifest != nullptr && create_with_libarchive(*manifest, tmp_archive, out_fmt, iso ? inspect_iso(src_path) : IsoImage{}) &&
                  (!iso || copy_iso_labels(src_path, tmp_archive));
    } catch (const Interrupted&) {
        std::error_code rm_ec;
        fs::remove(tmp_archive, rm_ec);
        throw;
    }
    if (!created) {
        Logger::log(LogLevel::Error, "Archive creation failed: " + tmp_archive.string(), get_name());
        fs::remove_all(content.temp_dir);
        // create_with_libarchive may have already opened/partially written tmp_archive
        // before failing mid-stream; don't leak the truncated file.
        std::error_code rm_ec;
        fs::remove(tmp_archive, rm_ec);
        throw std::runtime_error("ArchiveProcessor: create_with_libarchive failed");
    }

    std::error_code ec;
    if (!fs::exists(tmp_archive, ec) || ec) {
        Logger::log(LogLevel::Error, "Compressed archive not found: " + tmp_archive.string(), get_name());
        fs::remove_all(content.temp_dir);
        throw std::runtime_error("ArchiveProcessor: tmp archive missing");
    }

    // only an archive that reads back as its manifest may replace the original
    std::string diff;
    try {
        diff = compare_archive_manifest(tmp_archive, *manifest);
    } catch (const Interrupted&) {
        fs::remove(tmp_archive, ec);
        throw;
    }
    if (!diff.empty()) {
        fs::remove_all(content.temp_dir);
        fs::remove(tmp_archive, ec);
        // libarchive changes some names that an image can hold without extensions
        if (out_fmt == ContainerFormat::Iso) {
            Logger::log(LogLevel::Info, "Disc image that can't be written the same (" + diff + "), left as is: " + src_path.string(), get_name());
            return {};
        }
        throw std::runtime_error("ArchiveProcessor: the rebuilt archive differs from its source at " + diff);
    }

    chisel::cleanup_temp_dir(content.temp_dir, get_name());

    Logger::log(LogLevel::Debug, "Exiting finalize_extraction for " + tmp_archive.string(), get_name());
    return tmp_archive;
}

bool ArchiveProcessor::is_signed(const std::filesystem::path& file_path) const {
    return archive_is_signed(file_path);
}

} // namespace chisel