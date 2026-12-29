//
// Created by Giuseppe Francione on 23/09/26.
//

#include "../../include/archive_manifest.hpp"
#include "../../include/logger.hpp"
#include "../../include/thread_pool.hpp"
#include "file_utils.hpp"
#include <archive.h>
#include <archive_entry.h>
#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstring>
#include <fstream>
#include <string>
#include <unordered_set>

namespace chisel {

namespace fs = std::filesystem;

namespace {

// windows paths stay short of MAX_PATH with room for the temp files made next to them,
// and no file system takes a name longer than 255
bool fits_path_limits(const fs::path& path) {
#ifdef _WIN32
    if (path.native().size() > 200) return false;
#endif
    return std::ranges::all_of(path, [](const fs::path& part) { return part.native().size() <= 255; });
}

/**
 * @brief A path in a new folder under @p dest_dir, named after the first free number from @p index on.
 */
fs::path separate_extraction_path(const std::string& name, const fs::path& dest_dir, const std::size_t index) {
    // keep the extension, processors may fall back on it; the name may hold bytes that no path can
    const auto dot = name.find_last_of("./");
    std::string leaf = "entry";
    if (dot != std::string::npos && name[dot] == '.' && dot > 0 && name[dot - 1] != '/' && name.size() - dot <= 16 &&
        std::all_of(name.begin() + static_cast<std::ptrdiff_t>(dot) + 1, name.end(), [](const unsigned char c) { return c < 0x80 && std::isalnum(c); })) {
        leaf += name.substr(dot);
    }
    for (std::size_t n = index;; ++n) {
        const auto dir = dest_dir / (".chisel-" + std::to_string(n));
        std::error_code ec;
        // false without an error for a folder that was there: another entry's, on any thread
        if (fs::create_directory(dir, ec)) return dir / leaf;
        if (ec && !fs::exists(fs::symlink_status(dir, ec))) return {};
    }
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
        check_stop();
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
int open_reader(archive* a, const fs::path& input) {
    archive_read_support_filter_all(a);
    archive_read_support_format_all(a);
    archive_read_set_options(a, "hdrcharset=UTF-8");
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

    return separate_extraction_path(name, dest_dir, index);
}

fs::path ExtractionPaths::next(std::string name) {
    std::ranges::replace(name, '\\', '/');
    fs::path out;
    // apfs refuses a name that isn't utf-8
    if (!valid_utf8(name) || !sanitize_archive_entry_path(name, dest_dir_, out) || !out.has_filename() || !fits_path_limits(out)) {
        return {};
    }
    const fs::path relative = out.lexically_relative(dest_dir_.lexically_normal());
    std::string key = relative.generic_string();
#if defined(_WIN32) || defined(__APPLE__)
    std::ranges::transform(key, key.begin(), [](const char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; });
#endif
    if (key.empty() || key == "." || taken_.contains(key)) return {};
    for (auto at = key.find('/'); at != std::string::npos; at = key.find('/', at + 1)) {
        if (const auto it = taken_.find(key.substr(0, at)); it != taken_.end() && !it->second) return {};
    }
    fs::path folder = dest_dir_;
    std::size_t depth = 0;
    auto part = relative.begin();
    for (auto at = key.find('/'); at != std::string::npos; at = key.find('/', at + 1), ++depth, ++part) {
        folder /= *part;
        if (!taken_.try_emplace(key.substr(0, at), true).second) continue;
        if (folders_.size() <= depth) folders_.resize(depth + 1);
        folders_[depth].push_back(folder);
    }
    taken_.emplace(std::move(key), false);
    return out;
}

void ExtractionPaths::create_folders() const {
    constexpr std::size_t kRun = 16;
    for (const auto& level : folders_) {
        run_parallel((level.size() + kRun - 1) / kRun, [&level](const std::size_t run) {
            // one that can't be created shows with the files that go into it
            std::error_code ec;
            for (std::size_t i = run * kRun; i < std::min(level.size(), (run + 1) * kRun); ++i) fs::create_directory(level[i], ec);
        });
    }
}

unique_FILE create_entry_file(fs::path& path, const std::string& name, const fs::path& dest_dir, const std::size_t index) {
    if (!path.empty()) {
        if (auto file = create_new_file(path)) return file;
    }
    path = separate_extraction_path(name, dest_dir, index);
    return path.empty() ? nullptr : create_new_file(path);
}

std::optional<ArchiveManifest> read_archive_manifest(const fs::path& input, const fs::path& dest_dir,
                                                     const std::string_view tag) {
    const std::unique_ptr<archive, decltype(&archive_read_free)> a(archive_read_new(), archive_read_free);
    if (!a) return std::nullopt;
    int r = open_reader(a.get(), input);
    if (r == ARCHIVE_WARN) {
        Logger::log(LogLevel::Warning, std::string("LIBARCHIVE WARN: ") + archive_error(a.get()), tag);
    } else if (r != ARCHIVE_OK) {
        Logger::log(LogLevel::Warning, "Can't open archive, left as it is: " + archive_error(a.get()), tag);
        return std::nullopt;
    }

    ArchiveManifest manifest;
    archive_entry* entry = nullptr;
    while ((r = archive_read_next_header(a.get(), &entry)) != ARCHIVE_EOF) {
        check_stop();
        // a warning can mean a name or owner that didn't convert, which couldn't be written back
        if (r != ARCHIVE_OK) {
            Logger::log(LogLevel::Warning, "Can't read entry, left as it is: " + archive_error(a.get()), tag);
            return std::nullopt;
        }

        ArchiveItem item;
        item.entry = std::shared_ptr<archive_entry>(archive_entry_clone(entry), archive_entry_free);
        if (!item.entry) return std::nullopt;
        manifest.format = std::max(manifest.format, archive_format(a.get()));

        // libarchive's writers refuse an entry without a name, so it couldn't go back
        if (const char* name = archive_entry_pathname(entry); name == nullptr || *name == '\0') {
            Logger::log(LogLevel::Warning, "Entry without a name, left as it is: " + input.string(), tag);
            return std::nullopt;
        }
        // attributes that libarchive reads but can't write
        const char* const flags = archive_entry_fflags_text(entry);
        if (flags != nullptr && archive_format(a.get()) == ARCHIVE_FORMAT_7ZIP &&
            (std::strstr(flags, "hidden") != nullptr || std::strstr(flags, "system") != nullptr)) {
            Logger::log(LogLevel::Warning, "7z with hidden or system files, left as it is: " + input.string(), tag);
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

std::string compare_archive_manifest(const fs::path& rebuilt, const ArchiveManifest& manifest) {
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
    if (open_reader(a.get(), rebuilt) < ARCHIVE_WARN) {
        return std::string("does not open: ") + archive_error(a.get());
    }
    const auto text = [](const char* s) { return std::string(s ? s : ""); };
    std::vector<char> got(64 * 1024);
    std::vector<char> want(64 * 1024);
    archive_entry* entry = nullptr;
    int r = archive_read_next_header(a.get(), &entry);
    // libarchive ends a 7z with the entries that hold no bytes: the empty files, then the folders in an order of its own
    const bool sevenzip = archive_format(a.get()) == ARCHIVE_FORMAT_7ZIP;
    std::vector<const ArchiveItem*> order;
    std::vector<const ArchiveItem*> empty;
    std::unordered_multiset<std::string> folders;
    for (const auto& item : manifest.items) {
        std::error_code ec;
        if (sevenzip && archive_entry_filetype(item.entry.get()) == AE_IFDIR) {
            folders.insert(text(archive_entry_pathname(item.entry.get())));
        } else {
            const bool bytes = !sevenzip || item.data.empty() || fs::file_size(item.data, ec) != 0;
            (bytes ? order : empty).push_back(&item);
        }
    }
    order.insert(order.end(), empty.begin(), empty.end());
    std::size_t index = 0;
    for (; r != ARCHIVE_EOF; r = archive_read_next_header(a.get(), &entry)) {
        if (r < ARCHIVE_WARN) return "entry " + std::to_string(index) + ": " + text(archive_error_string(a.get()));
        if (sevenzip && archive_entry_filetype(entry) == AE_IFDIR) {
            const auto folder = folders.find(text(archive_entry_pathname(entry)));
            if (folder == folders.end()) return text(archive_entry_pathname(entry)) + ": not in the source";
            folders.erase(folder);
            continue;
        }
        if (index >= order.size()) return text(archive_entry_pathname(entry)) + ": not in the source";
        const ArchiveItem& item = *order[index++];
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
            check_stop();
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
    if (index != order.size()) return text(archive_entry_pathname(order[index]->entry.get())) + ": missing";
    if (!folders.empty()) return *folders.begin() + ": missing";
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
    std::vector<char> buffer(64 * 1024);
    for (const auto& item : manifest.items) {
        std::unique_ptr<archive_entry, decltype(&archive_entry_free)> entry(
            archive_entry_clone(item.entry.get()), archive_entry_free);
        if (!entry) return false;

        // the reader ends a folder's name with a slash, which a 7z doesn't have
        if (archive_format(a) == ARCHIVE_FORMAT_7ZIP && archive_entry_filetype(entry.get()) == AE_IFDIR) {
            if (std::string name = archive_entry_pathname(entry.get()); name.size() > 1 && name.back() == '/') {
                name.pop_back();
                archive_entry_copy_pathname(entry.get(), name.c_str());
            }
        }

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
        const int r = archive_write_header(a, entry.get());
        if (r == ARCHIVE_WARN) {
            Logger::log(LogLevel::Warning, std::string("LIBARCHIVE WARN: ") + archive_error(a), tag);
        } else if (r != ARCHIVE_OK) {
            Logger::log(LogLevel::Error, "Can't write entry header: " + archive_error(a), tag);
            return false;
        }
        while (in && in.is_open()) {
            check_stop();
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
