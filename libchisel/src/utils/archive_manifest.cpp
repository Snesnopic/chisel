//
// Created by Giuseppe Francione on 23/09/26.
//

#include "../../include/archive_manifest.hpp"
#include "../../include/logger.hpp"
#include "file_utils.hpp"
#include <archive.h>
#include <archive_entry.h>
#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstring>
#include <fstream>
#include <string>

namespace chisel {

namespace fs = std::filesystem;

namespace {

// the zip reader zero-fills fields zips may lack (uid/gid, atime/ctime), which would add extra fields
std::shared_ptr<archive_entry> zip_entry_copy(archive_entry* source) {
    std::shared_ptr<archive_entry> entry(archive_entry_new(), archive_entry_free);
    if (!entry) return entry;
    archive_entry_copy_pathname(entry.get(), archive_entry_pathname(source));
    archive_entry_set_mode(entry.get(), archive_entry_mode(source));
    archive_entry_set_mtime(entry.get(), archive_entry_mtime(source), archive_entry_mtime_nsec(source));
    if (archive_entry_atime(source) != 0) archive_entry_set_atime(entry.get(), archive_entry_atime(source), 0);
    if (archive_entry_ctime(source) != 0) archive_entry_set_ctime(entry.get(), archive_entry_ctime(source), 0);
    if (archive_entry_uid(source) != 0 || archive_entry_gid(source) != 0) {
        archive_entry_set_uid(entry.get(), archive_entry_uid(source));
        archive_entry_set_gid(entry.get(), archive_entry_gid(source));
    }
    if (const char* target = archive_entry_symlink(source)) archive_entry_copy_symlink(entry.get(), target);
    if (archive_entry_size_is_set(source)) archive_entry_set_size(entry.get(), archive_entry_size(source));
    return entry;
}

// windows paths stay short of MAX_PATH with room for the temp files made next to them,
// and no file system takes a name longer than 255
bool fits_path_limits(const fs::path& path) {
#ifdef _WIN32
    if (path.native().size() > 200) return false;
#endif
    return std::ranges::all_of(path, [](const fs::path& part) { return part.native().size() <= 255; });
}

bool valid_utf8(const std::string_view text) {
    for (std::size_t i = 0; i < text.size();) {
        const auto lead = static_cast<unsigned char>(text[i]);
        std::size_t length = 1;
        char32_t code = lead;
        if (lead >= 0xF0 && lead <= 0xF4) {
            length = 4;
            code = lead & 0x07u;
        } else if (lead >= 0xE0) {
            length = lead <= 0xEF ? 3 : 0;
            code = lead & 0x0Fu;
        } else if (lead >= 0xC2) {
            length = 2;
            code = lead & 0x1Fu;
        } else if (lead >= 0x80) {
            return false;
        }
        if (length == 0 || i + length > text.size()) return false;
        for (std::size_t k = 1; k < length; ++k) {
            const auto next = static_cast<unsigned char>(text[i + k]);
            if ((next & 0xC0u) != 0x80u) return false;
            code = code << 6 | (next & 0x3Fu);
        }
        // overlong forms, surrogates and code points past U+10FFFF
        if ((length == 3 && (code < 0x800 || (code >= 0xD800 && code <= 0xDFFF))) ||
            (length == 4 && (code < 0x10000 || code > 0x10FFFF))) {
            return false;
        }
        i += length;
    }
    return true;
}

fs::path extraction_path(archive_entry* entry, const fs::path& dest_dir, const std::size_t index) {
    const char* raw = archive_entry_pathname(entry);
    return entry_extraction_path(raw != nullptr ? raw : "", dest_dir, index);
}

bool extract_data(archive* a, archive_entry* entry, const fs::path& out, const std::string_view tag) {
    std::ofstream os(out, std::ios::binary);
    if (!os) {
        Logger::log(LogLevel::Error, "Can't create " + out.string(), tag);
        return false;
    }
    const void* block = nullptr;
    std::size_t size = 0;
    la_int64_t offset = 0;
    la_int64_t end = 0;
    int r = ARCHIVE_OK;
    while ((r = archive_read_data_block(a, &block, &size, &offset)) == ARCHIVE_OK) {
        // sparse entries skip their holes
        if (offset != end) os.seekp(offset);
        os.write(static_cast<const char*>(block), static_cast<std::streamsize>(size));
        end = offset + static_cast<la_int64_t>(size);
    }
    os.close();
    // a damaged archive is the input's fault, a failed write is chisel's
    if (r != ARCHIVE_EOF) {
        Logger::log(LogLevel::Warning, "Can't extract " + out.filename().string() + ", left as it is: " + archive_error(a), tag);
        return false;
    }
    if (!os) {
        Logger::log(LogLevel::Error, "Can't write " + out.string(), tag);
        return false;
    }
    if (archive_entry_size_is_set(entry) && end < archive_entry_size(entry)) {
        std::error_code ec;
        fs::resize_file(out, static_cast<std::uintmax_t>(archive_entry_size(entry)), ec);
        if (ec) return false;
    }
    return true;
}

// entries holding a package signature, or the digests it signs
/**
 * @brief Opens an archive for reading the way every manifest is read.
 */
int open_reader(archive* a, const fs::path& input, const bool zip_only) {
    if (zip_only) {
        archive_read_support_format_zip(a);
    } else {
        archive_read_support_filter_all(a);
        archive_read_support_format_all(a);
        archive_read_set_options(a, "hdrcharset=UTF-8");
    }
    // __MACOSX entries are entries: a zip read through its directory would otherwise hide them, read streaming it wouldn't
    archive_read_set_options(a, "zip:!mac-ext");
#ifdef _WIN32
    return archive_read_open_filename_w(a, input.wstring().c_str(), 10240);
#else
    return archive_read_open_filename(a, input.string().c_str(), 10240);
#endif
}

bool is_signature_entry(std::string name) {
    for (auto& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (name.starts_with("meta-inf/") && name.find('/', 9) == std::string::npos) {
        const auto leaf = std::string_view(name).substr(9);
        for (const std::string_view suffix : {".sf", ".rsa", ".dsa", ".ec"}) {
            if (leaf.ends_with(suffix)) return true;
        }
        for (const std::string_view signature : {"cose.sig", "documentsignatures.xml", "macrosignatures.xml",
                                                 "packagesignatures.xml", "signatures.xml"}) {
            if (leaf == signature) return true;
        }
        return leaf.starts_with("sig-");
    }
    // appx/msix packages fail to install once their block map is stale, even when unsigned
    return name == "appxsignature.p7x" || name == "appxblockmap.xml" || name == ".signature.p7s" ||
           name.starts_with("_xmlsignatures/") || name.starts_with("package/services/digital-signature/") ||
           name.find("/_codesignature/") != std::string::npos;
}

// apk signature scheme v2 and later put a block ending with this magic right before the central directory
bool has_apk_signing_block(std::ifstream& in, const std::uint64_t size) {
    constexpr std::uint64_t kEndRecord = 22;
    const auto tail_size = std::min<std::uint64_t>(size, kEndRecord + 0xFFFF);
    std::string tail(tail_size, '\0');
    in.seekg(static_cast<std::streamoff>(size - tail_size));
    if (!in.read(tail.data(), static_cast<std::streamsize>(tail_size))) return false;
    const auto end_record = tail.rfind("PK\x05\x06");
    if (end_record == std::string::npos || end_record + kEndRecord > tail.size()) return false;
    const auto directory = read_le32(reinterpret_cast<const uint8_t*>(tail.data() + end_record + 16));
    if (directory < 16 || directory > size) return false;
    std::string magic(16, '\0');
    in.seekg(directory - 16);
    return in.read(magic.data(), 16) && magic == "APK Sig Block 42";
}

} // namespace

bool archive_is_signed(const fs::path& input) {
    std::ifstream in(input, std::ios::binary | std::ios::ate);
    std::string magic(4, '\0');
    const auto size = in ? static_cast<std::uint64_t>(in.tellg()) : 0;
    in.seekg(0);
    if (size < 4 || !in.read(magic.data(), 4) || magic != "PK\x03\x04") return false;
    if (has_apk_signing_block(in, size)) return true;

    const std::unique_ptr<archive, decltype(&archive_read_free)> a(archive_read_new(), archive_read_free);
    if (!a) return false;
    archive_read_support_format_zip(a.get());
#ifdef _WIN32
    if (archive_read_open_filename_w(a.get(), input.wstring().c_str(), 10240) != ARCHIVE_OK) return false;
#else
    if (archive_read_open_filename(a.get(), input.string().c_str(), 10240) != ARCHIVE_OK) return false;
#endif
    archive_entry* entry = nullptr;
    int r = ARCHIVE_OK;
    while ((r = archive_read_next_header(a.get(), &entry)) == ARCHIVE_OK || r == ARCHIVE_WARN) {
        if (const char* name = archive_entry_pathname(entry); name != nullptr && is_signature_entry(name)) return true;
    }
    return false;
}

std::string archive_error(archive* a) {
    const char* message = archive_error_string(a);
    return message != nullptr ? message : "no reason given";
}

fs::path entry_extraction_path(std::string name, const fs::path& dest_dir, const std::size_t index) {
    for (auto& c : name) {
        if (c == '\\') c = '/';
    }

    std::error_code ec;
    fs::path out;
    // apfs refuses a name that isn't utf-8
    if (valid_utf8(name) && sanitize_archive_entry_path(name, dest_dir, out) && out.has_filename() && fits_path_limits(out) &&
        out != dest_dir.lexically_normal() && !fs::exists(fs::symlink_status(out, ec))) {
        fs::create_directories(out.parent_path(), ec);
        if (!ec && fs::is_directory(out.parent_path(), ec)) return out;
    }

    // keep the extension, processors may fall back on it
    const auto extension = fs::path(name).extension().string();
    const auto leaf = "entry" + (extension.size() <= 16 ? extension : std::string{});
    for (std::size_t n = index;; ++n) {
        const auto dir = dest_dir / (".chisel-" + std::to_string(n));
        if (fs::exists(fs::symlink_status(dir, ec))) continue;
        fs::create_directories(dir, ec);
        return ec ? fs::path{} : dir / leaf;
    }
}

std::optional<ArchiveManifest> read_archive_manifest(const fs::path& input, const fs::path& dest_dir,
                                                     const bool zip_only, const std::string_view tag) {
    const std::unique_ptr<archive, decltype(&archive_read_free)> a(archive_read_new(), archive_read_free);
    if (!a) return std::nullopt;
    int r = open_reader(a.get(), input, zip_only);
    if (r == ARCHIVE_WARN) {
        Logger::log(LogLevel::Warning, std::string("LIBARCHIVE WARN: ") + archive_error(a.get()), tag);
    } else if (r != ARCHIVE_OK) {
        Logger::log(LogLevel::Warning, "Can't open archive, left as it is: " + archive_error(a.get()), tag);
        return std::nullopt;
    }

    ArchiveManifest manifest;
    archive_entry* entry = nullptr;
    while ((r = archive_read_next_header(a.get(), &entry)) != ARCHIVE_EOF) {
        // a warning can mean a name or owner that didn't convert, which couldn't be written back
        if (r != ARCHIVE_OK) {
            Logger::log(LogLevel::Warning, "Can't read entry, left as it is: " + archive_error(a.get()), tag);
            return std::nullopt;
        }

        const bool zip = (archive_format(a.get()) & ARCHIVE_FORMAT_BASE_MASK) == ARCHIVE_FORMAT_ZIP;
        ArchiveItem item;
        item.entry = zip ? zip_entry_copy(entry)
                         : std::shared_ptr<archive_entry>(archive_entry_clone(entry), archive_entry_free);
        if (!item.entry) return std::nullopt;
        manifest.format = std::max(manifest.format, archive_format(a.get()));
        if (const char* format_name = archive_format_name(a.get())) {
            item.stored = std::strstr(format_name, "(uncompressed)") != nullptr;
        }

        // libarchive's writers refuse an entry without a name, so it couldn't go back
        if (const char* name = archive_entry_pathname(entry); name == nullptr || *name == '\0') {
            Logger::log(LogLevel::Warning, "Entry without a name, left as it is: " + input.string(), tag);
            return std::nullopt;
        }
        if (archive_entry_filetype(entry) == AE_IFREG && archive_entry_hardlink(entry) == nullptr) {
            item.data = extraction_path(entry, dest_dir, manifest.items.size());
            if (item.data.empty() || !extract_data(a.get(), entry, item.data, tag)) return std::nullopt;
        } else if (archive_read_data_skip(a.get()) != ARCHIVE_OK) {
            Logger::log(LogLevel::Warning, "Can't skip entry, left as it is: " + archive_error(a.get()), tag);
            return std::nullopt;
        }
        manifest.items.push_back(std::move(item));
    }
    return manifest;
}

std::string compare_archive_manifest(const fs::path& rebuilt, const ArchiveManifest& manifest, const bool zip_only) {
    const auto start = std::chrono::steady_clock::now();
    const struct Timer {
        const fs::path& path;
        std::chrono::steady_clock::time_point start;
        ~Timer() {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
            Logger::log(LogLevel::Debug, "Rebuild check of " + path.string() + " took " + std::to_string(ms.count()) + " ms",
                        "ArchiveManifest");
        }
    } timer{rebuilt, start};
    const std::unique_ptr<archive, decltype(&archive_read_free)> a(archive_read_new(), archive_read_free);
    if (!a) return "no reader";
    if (open_reader(a.get(), rebuilt, zip_only) < ARCHIVE_WARN) {
        return std::string("does not open: ") + archive_error(a.get());
    }
    const auto text = [](const char* s) { return std::string(s ? s : ""); };
    std::vector<char> got(64 * 1024);
    std::vector<char> want(64 * 1024);
    archive_entry* entry = nullptr;
    std::size_t index = 0;
    int r = ARCHIVE_OK;
    while ((r = archive_read_next_header(a.get(), &entry)) != ARCHIVE_EOF) {
        if (r < ARCHIVE_WARN) return "entry " + std::to_string(index) + ": " + text(archive_error_string(a.get()));
        if (index >= manifest.items.size()) return text(archive_entry_pathname(entry)) + ": not in the source";
        const ArchiveItem& item = manifest.items[index++];
        const std::string name = text(archive_entry_pathname(item.entry.get()));
        if (text(archive_entry_pathname(entry)) != name) return name + ": now named " + text(archive_entry_pathname(entry));
        if (archive_entry_filetype(entry) != archive_entry_filetype(item.entry.get())) return name + ": different type";
        if (text(archive_entry_symlink(entry)) != text(archive_entry_symlink(item.entry.get())) ||
            text(archive_entry_hardlink(entry)) != text(archive_entry_hardlink(item.entry.get()))) {
            return name + ": different link";
        }
        if (item.data.empty()) continue;
        std::ifstream in(item.data, std::ios::binary);
        if (!in) return name + ": can't read " + item.data.string();
        for (;;) {
            const la_ssize_t n = archive_read_data(a.get(), got.data(), got.size());
            if (n < 0) return name + ": " + text(archive_error_string(a.get()));
            in.read(want.data(), n);
            if (in.gcount() != n || !std::equal(got.begin(), got.begin() + n, want.begin())) {
                return name + ": different data";
            }
            if (n == 0) break;
        }
        if (in.peek() != std::ifstream::traits_type::eof()) return name + ": data cut short";
    }
    if (index != manifest.items.size()) return text(archive_entry_pathname(manifest.items[index].entry.get())) + ": missing";
    return {};
}

std::vector<fs::path> manifest_files(const ArchiveManifest& manifest) {
    std::vector<fs::path> files;
    for (const auto& item : manifest.items) {
        if (!item.data.empty()) files.push_back(item.data);
    }
    return files;
}

bool write_archive_manifest(archive* a, const ArchiveManifest& manifest, const std::string_view tag) {
    const bool zip = (archive_format(a) & ARCHIVE_FORMAT_BASE_MASK) == ARCHIVE_FORMAT_ZIP;
    std::vector<char> buffer(64 * 1024);
    for (const auto& item : manifest.items) {
        std::unique_ptr<archive_entry, decltype(&archive_entry_free)> entry(
            archive_entry_clone(item.entry.get()), archive_entry_free);
        // epub, odf and openraster forbid extra fields on a leading stored mimetype, libarchive adds none without times and owner
        const char* name = archive_entry_pathname(item.entry.get());
        if (zip && item.stored && &item == &manifest.items.front() && name != nullptr &&
            std::strcmp(name, "mimetype") == 0) {
            entry.reset(archive_entry_new());
            if (entry) {
                archive_entry_copy_pathname(entry.get(), "mimetype");
                archive_entry_set_mode(entry.get(), archive_entry_mode(item.entry.get()));
            }
        }
        if (!entry) return false;

        std::ifstream in;
        if (!item.data.empty()) {
            std::error_code ec;
            const auto size = fs::file_size(item.data, ec);
            in.open(item.data, std::ios::binary);
            if (ec || !in) {
                Logger::log(LogLevel::Error, "Can't read " + item.data.string(), tag);
                return false;
            }
            archive_entry_set_size(entry.get(), static_cast<la_int64_t>(size));
            archive_entry_sparse_clear(entry.get());
        }
        if (zip) {
            if (item.stored) {
                archive_write_zip_set_compression_store(a);
            } else {
                archive_write_zip_set_compression_deflate(a);
            }
        }

        const int r = archive_write_header(a, entry.get());
        if (r == ARCHIVE_WARN) {
            Logger::log(LogLevel::Warning, std::string("LIBARCHIVE WARN: ") + archive_error(a), tag);
        } else if (r != ARCHIVE_OK) {
            Logger::log(LogLevel::Error, "Can't write entry header: " + archive_error(a), tag);
            return false;
        }
        while (in && in.is_open()) {
            in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
            if (const auto got = in.gcount(); got > 0 &&
                archive_write_data(a, buffer.data(), static_cast<std::size_t>(got)) < 0) {
                Logger::log(LogLevel::Error, "Can't write entry data: " + archive_error(a), tag);
                return false;
            }
        }
        if (archive_write_finish_entry(a) < ARCHIVE_WARN) {
            Logger::log(LogLevel::Error, "Can't finish entry: " + archive_error(a), tag);
            return false;
        }
    }
    return true;
}

} // namespace chisel
