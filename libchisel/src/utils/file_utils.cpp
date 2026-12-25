//
// Created by Giuseppe Francione on 17/11/25.
//

#include <filesystem>
#include "../../include/file_utils.hpp"

#include <sstream>

#include "../../include/logger.hpp"
#include "../../include/random_utils.hpp"
#include "../../include/thread_pool.hpp"
#include <algorithm>
#include <cstring>
#include <system_error>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <sys/acl.h>
#include <sys/attr.h>
#endif
#if defined(__APPLE__) || defined(__linux__)
#include <sys/xattr.h>
#endif


namespace chisel {
    namespace fs = std::filesystem;

    uint16_t read_le16(const uint8_t* p) {
        return static_cast<uint16_t>(p[0] | (p[1] << 8));
    }

    uint32_t read_le32(const uint8_t* p) {
        return uint32_t{p[0]} | uint32_t{p[1]} << 8 | uint32_t{p[2]} << 16 | uint32_t{p[3]} << 24;
    }

    uint64_t read_le64(const uint8_t* p) {
        return static_cast<uint64_t>(read_le32(p)) | (static_cast<uint64_t>(read_le32(p + 4)) << 32);
    }

    void write_le16(uint8_t* p, const uint16_t v) {
        p[0] = v & 0xFF; p[1] = (v >> 8) & 0xFF;
    }

    void write_le32(uint8_t* p, const uint32_t v) {
        p[0] = v & 0xFF; p[1] = (v >> 8) & 0xFF; p[2] = (v >> 16) & 0xFF; p[3] = (v >> 24) & 0xFF;
    }

    void write_le64(uint8_t* p, const uint64_t v) {
        write_le32(p, static_cast<uint32_t>(v)); write_le32(p + 4, static_cast<uint32_t>(v >> 32));
    }

    uint16_t read_be16(const uint8_t* p) {
        return static_cast<uint16_t>((p[0] << 8) | p[1]);
    }

    uint32_t read_be32(const uint8_t* p) {
        return uint32_t{p[0]} << 24 | uint32_t{p[1]} << 16 | uint32_t{p[2]} << 8 | uint32_t{p[3]};
    }

    void write_be16(uint8_t* p, const uint16_t v) {
        p[0] = (v >> 8) & 0xFF; p[1] = v & 0xFF;
    }

    void write_be32(uint8_t* p, const uint32_t v) {
        p[0] = (v >> 24) & 0xFF; p[1] = (v >> 16) & 0xFF; p[2] = (v >> 8) & 0xFF; p[3] = v & 0xFF;
    }

    uint64_t read_be64(const uint8_t* p) {
        return (static_cast<uint64_t>(read_be32(p)) << 32) | read_be32(p + 4);
    }

    void write_be64(uint8_t* p, const uint64_t v) {
        write_be32(p, static_cast<uint32_t>(v >> 32));
        write_be32(p + 4, static_cast<uint32_t>(v & 0xFFFFFFFFu));
    }

    uint64_t read_le(const uint8_t* p, const int n) {
        uint64_t v = 0;
        for (int i = n - 1; i >= 0; --i) v = v << 8 | p[i];
        return v;
    }

    uint64_t read_be(const uint8_t* p, const int n) {
        uint64_t v = 0;
        for (int i = 0; i < n; ++i) v = v << 8 | p[i];
        return v;
    }

    void write_le(uint8_t* p, uint64_t v, const int n) {
        for (int i = 0; i < n; ++i, v >>= 8) p[i] = static_cast<uint8_t>(v);
    }

    void write_be(uint8_t* p, uint64_t v, const int n) {
        for (int i = n - 1; i >= 0; --i, v >>= 8) p[i] = static_cast<uint8_t>(v);
    }

    uint32_t align4(const uint32_t v) {
        return (v + 3) & ~3u;
    }

    // format zero-padded index for sorting
    std::string format_index(const size_t index) {
        std::ostringstream oss;
        oss << std::setw(4) << std::setfill('0') << index;
        return oss.str();
    }

#ifdef _WIN32
    std::wstring long_path(const std::filesystem::path &path) {
        std::error_code ec;
        const auto absolute = std::filesystem::absolute(path, ec);
        if (ec) return path.wstring();
        auto native = absolute.wstring();
        // already prefixed, or a device
        if (native.starts_with(L"\\\\?\\") || native.starts_with(L"\\\\.\\")) return native;
        if (native.starts_with(L"\\\\")) return L"\\\\?\\UNC" + native.substr(1);
        return L"\\\\?\\" + native;
    }
#endif

    FILE *open_file(const std::filesystem::path &path, const char *mode) {
#ifdef _WIN32
        // On Windows, convert mode to wstring and use _wfopen, which accepts
        // wide-char paths (UTF-16), supporting Unicode and long paths.
        std::wstring wmode;
        for (const char *p = mode; *p; ++p) wmode += static_cast<wchar_t>(*p);
        return _wfopen(long_path(path).c_str(), wmode.c_str());
#else
        return std::fopen(path.string().c_str(), mode);
#endif
    }

    unique_FILE create_new_file(const std::filesystem::path &path) {
#ifdef _WIN32
        // not long_path: behind its prefix "NUL" is a file like any other, that readers without it then can't open
        unique_FILE file(_wfopen(path.c_str(), L"wbx"));
        // a device, like NUL, keeps nothing
        if (file && GetFileType(reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(file.get())))) != FILE_TYPE_DISK) return nullptr;
        return file;
#else
        // not every fopen knows "x"
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
        if (fd < 0) return nullptr;
        unique_FILE file(::fdopen(fd, "wb"));
        if (!file) ::close(fd);
        return file;
#endif
    }

    namespace {
        // at most max bytes of text, not splitting a utf-8 sequence
        std::u8string utf8_prefix(std::u8string text, const std::size_t max) {
            if (text.size() <= max) return text;
            std::size_t cut = max;
            while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) --cut;
            text.resize(cut);
            return text;
        }

        std::filesystem::path short_stem(const std::filesystem::path &file) {
            return utf8_prefix(file.stem().u8string(), 32);
        }

        std::filesystem::path short_extension(const std::filesystem::path &file) {
            auto extension = file.extension().u8string();
            if (extension.size() > 16) extension.clear();
            return extension;
        }
    } // namespace

    std::filesystem::path short_name(const std::filesystem::path &file) {
        auto name = short_stem(file);
        name += short_extension(file);
        return name;
    }

    std::filesystem::path temp_name(const std::filesystem::path &file, const std::string_view tag,
                                    const std::string_view extension) {
        auto name = short_stem(file);
        name += std::string(tag) + RandomUtils::random_suffix();
        if (extension.empty()) name += short_extension(file);
        else name += std::string(extension);
        return name;
    }

    std::filesystem::path make_temp_dir_for(const std::filesystem::path &input_path, const std::string &prefix) {
        // use a common base dir inside temp
        const auto base_tmp = std::filesystem::temp_directory_path() /
                              ("chisel-" + prefix);

        std::error_code ec;
        std::filesystem::create_directories(base_tmp, ec);

        // the stem only makes the folder recognizable, and a long one eats into path length limits
        std::filesystem::path dir_name = prefix + "_";
        dir_name += short_stem(input_path);
        dir_name += "_" + RandomUtils::random_suffix();
        auto dir = base_tmp / dir_name;

        std::filesystem::create_directories(dir, ec);
        if (ec) {
            Logger::log(LogLevel::Error,
                        "Failed to create temp dir: " + dir.string() + " (" + ec.message() + ")",
                        "FileUtils");
        }
        return dir;
    }

    void cleanup_temp_dir(const std::filesystem::path &dir, const std::string_view tag) {
        std::error_code ec;
        // thousands of files take a while one by one: idle threads help with them, not with the folders
        constexpr std::size_t kRun = 64;
        std::vector<fs::path> files;
        for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code type_ec;
            if (it->is_regular_file(type_ec)) files.push_back(it->path());
        }
        if (files.size() > kRun) {
            try {
                run_parallel((files.size() + kRun - 1) / kRun, [&files](const std::size_t run) {
                    std::error_code remove_ec;
                    for (std::size_t i = run * kRun; i < std::min(files.size(), (run + 1) * kRun); ++i) fs::remove(files[i], remove_ec);
                });
            } catch (const Interrupted&) {
                // the rest goes below
            }
        }
        std::filesystem::remove_all(dir, ec);
        if (ec) {
            Logger::log(LogLevel::Warning, "Can't remove temp dir: " + dir.string() + " (" + ec.message() + ")", tag);
        } else {
            Logger::log(LogLevel::Debug, "Removed temp dir: " + dir.string(), tag);
        }
    }

    std::string to_lower_copy(std::string s) {
        for (auto &c: s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    }

    bool path_is_within(const fs::path &normalized, const fs::path &base) {
        const auto ns = normalized.string();
        const auto bs = base.string();

        if (ns.size() < bs.size()) return false;
        if (!ns.starts_with(bs)) return false;
        // require an exact match or a path-separator boundary right after the
        // prefix, so a sibling like "bs-evil" isn't mistaken for a descendant
        return ns.size() == bs.size() || ns[bs.size()] == '/' || ns[bs.size()] == fs::path::preferred_separator;
    }

    bool sanitize_archive_entry_path(const std::string &entry_name, const fs::path &dest_dir, fs::path &out_path) {
        if (entry_name.empty()) return false;
        // Check for null bytes (poisoning)
        if (entry_name.find('\0') != std::string::npos) return false;

        std::string s = entry_name;
        // Normalize separators
        for (auto &c: s) { if (c == '\\') c = '/'; }
        // Remove absolute path indicators at start
        while (!s.empty() && s.front() == '/') s.erase(s.begin());

        fs::path candidate = fs::path(dest_dir) / fs::path(s).relative_path();

        // Lexically normalize to resolve ".."
        auto normalized = candidate.lexically_normal();
        auto base = fs::path(dest_dir).lexically_normal();

        if (!path_is_within(normalized, base)) return false;

        out_path = normalized;
        return true;
    }
    // helper to write buffer into file
    bool write_file(const std::filesystem::path &path, const std::vector<uint8_t> &buf) {
        return write_file(path, buf.data(), buf.size());
    }

    bool write_file(const std::filesystem::path &path, const void* data, const std::size_t size) {
        std::ofstream out(path, std::ios::binary);
        if (!out) return false;
        out.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
        // closing flushes the buffer, where a full disk shows up
        out.close();
        return !out.fail();
    }

    bool read_file(const std::filesystem::path &path, std::vector<uint8_t> &buf) {
        std::ifstream in(path, std::ios::binary);
        if (!in) return false;
        buf.assign(std::istreambuf_iterator(in), {});
        return true;
    }

    bool file_contains(const std::filesystem::path& path, const std::string_view needle) {
        return file_contains(path, {needle});
    }

    bool file_contains(const std::filesystem::path& path, const std::initializer_list<std::string_view> needles,
                       std::uint64_t limit) {
        std::ifstream in(path, std::ios::binary);
        std::size_t longest = 0;
        for (const auto needle : needles) {
            if (needle.empty()) return false;
            longest = std::max(longest, needle.size());
        }
        if (!in || longest == 0) return false;
        std::vector<char> buffer(std::max<std::size_t>(1 << 20, longest * 2));
        std::size_t kept = 0;
        for (;;) {
            const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size() - kept, limit));
            in.read(buffer.data() + kept, static_cast<std::streamsize>(want));
            const auto got = static_cast<std::size_t>(in.gcount());
            limit -= got;
            const std::size_t filled = kept + got;
            const std::string_view chunk(buffer.data(), filled);
            for (const auto needle : needles) {
                if (chunk.find(needle) != std::string_view::npos) return true;
            }
            if (got == 0 || !in || limit == 0) return false;
            // the tail may hold the start of a match that continues in the next chunk
            kept = std::min(filled, longest - 1);
            std::memmove(buffer.data(), buffer.data() + filled - kept, kept);
        }
    }

    std::vector<uint8_t> read_file(const std::filesystem::path& path) {
        std::ifstream file(path, std::ios::binary | std::ios::ate);
        if (!file) throw std::runtime_error("cannot open file: " + path.string());
        const auto size = file.tellg();
        if (size < 0) throw std::runtime_error("cannot read the size of " + path.string());
        file.seekg(0, std::ios::beg);
        std::vector<uint8_t> buffer(static_cast<std::size_t>(size));
        if (!file.read(reinterpret_cast<char*>(buffer.data()), size)) {
            throw std::runtime_error("error reading file: " + path.string());
        }
        return buffer;
    }

    bool same_file_content(const std::filesystem::path& a, const std::filesystem::path& b) {
        if (fs::file_size(a) != fs::file_size(b)) return false;
        std::ifstream fa(a, std::ios::binary), fb(b, std::ios::binary);
        std::vector<char> ba(1 << 20), bb(1 << 20);
        while (fa && fb) {
            fa.read(ba.data(), static_cast<std::streamsize>(ba.size()));
            fb.read(bb.data(), static_cast<std::streamsize>(bb.size()));
            if (fa.gcount() != fb.gcount() || std::memcmp(ba.data(), bb.data(), static_cast<size_t>(fa.gcount())) != 0) return false;
        }
        return true;
    }

    bool same_file_range(const std::filesystem::path& a, const uint64_t start_a,
                         const std::filesystem::path& b, const uint64_t start_b, const uint64_t size) {
        std::ifstream fa(a, std::ios::binary), fb(b, std::ios::binary);
        if (!fa || !fb) return false;
        fa.seekg(static_cast<std::streamoff>(start_a));
        fb.seekg(static_cast<std::streamoff>(start_b));

        std::vector<char> bufa(1 << 20), bufb(1 << 20);
        uint64_t left = size;
        while (left > 0) {
            const auto chunk = static_cast<std::streamsize>(std::min<uint64_t>(bufa.size(), left));
            fa.read(bufa.data(), chunk);
            fb.read(bufb.data(), chunk);
            if (!fa || !fb) return false;
            if (std::memcmp(bufa.data(), bufb.data(), static_cast<size_t>(chunk)) != 0) return false;
            left -= static_cast<uint64_t>(chunk);
        }
        return true;
    }
    bool replaceable_in_place(const std::filesystem::path& file) {
#ifdef _WIN32
        // ask for the rights replacing needs, so attribute and ACLs both count; a file in use isn't refused here
        const auto denied = [](const fs::path& target, const DWORD access, const DWORD flags) {
            const HANDLE handle = CreateFileW(target.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                              nullptr, OPEN_EXISTING, flags, nullptr);
            if (handle != INVALID_HANDLE_VALUE) {
                CloseHandle(handle);
                return false;
            }
            return GetLastError() == ERROR_ACCESS_DENIED;
        };
        const auto folder = file.has_parent_path() ? file.parent_path() : fs::path(".");
        return !denied(file, FILE_WRITE_DATA, FILE_ATTRIBUTE_NORMAL) &&
               !denied(folder, FILE_ADD_FILE, FILE_FLAG_BACKUP_SEMANTICS);
#else
        // access() also accounts for the user the run is under, groups and ACLs
        const auto folder = file.has_parent_path() ? file.parent_path() : fs::path(".");
        return ::access(file.c_str(), W_OK) == 0 && ::access(folder.c_str(), W_OK) == 0;
#endif
    }

    std::optional<std::pair<std::uint64_t, std::uint64_t>> file_identity(const std::filesystem::path& file) {
#ifdef _WIN32
        const HANDLE handle = CreateFileW(file.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                          nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) return std::nullopt;
        BY_HANDLE_FILE_INFORMATION info{};
        const bool known = GetFileInformationByHandle(handle, &info) != 0;
        CloseHandle(handle);
        if (!known) return std::nullopt;
        return std::pair{static_cast<std::uint64_t>(info.dwVolumeSerialNumber),
                         static_cast<std::uint64_t>(info.nFileIndexHigh) << 32 | info.nFileIndexLow};
#else
        struct stat st{};
        if (::stat(file.c_str(), &st) != 0) return std::nullopt;
        return std::pair{static_cast<std::uint64_t>(st.st_dev), static_cast<std::uint64_t>(st.st_ino)};
#endif
    }

    void copy_file_metadata([[maybe_unused]] const std::filesystem::path& from, [[maybe_unused]] const std::filesystem::path& to) {
#ifndef _WIN32
        struct stat st{};
        if (::stat(from.c_str(), &st) != 0) return;
        // the owner only if allowed; the group alone is allowed for any group the user is in
        if (::chown(to.c_str(), st.st_uid, st.st_gid) != 0) {
            [[maybe_unused]] const int ignored = ::chown(to.c_str(), static_cast<uid_t>(-1), st.st_gid);
        }
        // after chown, which may clear the set-user-ID and set-group-ID bits
        ::chmod(to.c_str(), st.st_mode & 07777);
#ifdef __APPLE__
        // the creation date, which a replacement would otherwise take from when chisel wrote it
        attrlist attrs{};
        attrs.bitmapcount = ATTR_BIT_MAP_COUNT;
        attrs.commonattr = ATTR_CMN_CRTIME;
        ::setattrlist(to.c_str(), &attrs, &st.st_birthtimespec, sizeof(st.st_birthtimespec), 0);
#endif
#endif
#if defined(__APPLE__) || defined(__linux__)
        // Finder tags and comments, quarantine, where it came from; on Linux also the access control list
#ifdef __APPLE__
        const auto list = [](const char* path, char* buf, std::size_t size) { return ::listxattr(path, buf, size, 0); };
        const auto get = [](const char* path, const char* name, void* buf, std::size_t size) {
            return ::getxattr(path, name, buf, size, 0, 0);
        };
        const auto set = [](const char* path, const char* name, const void* buf, std::size_t size) {
            return ::setxattr(path, name, buf, size, 0, 0);
        };
#else
        const auto list = [](const char* path, char* buf, std::size_t size) { return ::listxattr(path, buf, size); };
        const auto get = [](const char* path, const char* name, void* buf, std::size_t size) {
            return ::getxattr(path, name, buf, size);
        };
        const auto set = [](const char* path, const char* name, const void* buf, std::size_t size) {
            return ::setxattr(path, name, buf, size, 0);
        };
#endif
        const ssize_t names_size = list(from.c_str(), nullptr, 0);
        if (names_size <= 0) return;
        std::vector<char> names(static_cast<std::size_t>(names_size));
        const ssize_t got = list(from.c_str(), names.data(), names.size());
        if (got <= 0) return;
        for (std::size_t at = 0; at < static_cast<std::size_t>(got); at += std::strlen(names.data() + at) + 1) {
            const char* name = names.data() + at;
            const ssize_t value_size = get(from.c_str(), name, nullptr, 0);
            if (value_size < 0) continue;
            std::vector<char> value(static_cast<std::size_t>(value_size));
            if (get(from.c_str(), name, value.data(), value.size()) != value_size) continue;
            set(to.c_str(), name, value.data(), value.size());
        }
#endif
    }

    std::function<void(const std::filesystem::path&)> keep_access_control_list([[maybe_unused]] const std::filesystem::path& file) {
#ifdef __APPLE__
        acl_t acl = acl_get_file(file.c_str(), ACL_TYPE_EXTENDED);
        if (acl == nullptr) return [](const std::filesystem::path&) {};
        std::shared_ptr<std::remove_pointer_t<acl_t>> owned(acl, [](const acl_t a) { acl_free(a); });
        return [owned](const std::filesystem::path& target) { acl_set_file(target.c_str(), ACL_TYPE_EXTENDED, owned.get()); };
#else
        return [](const std::filesystem::path&) {};
#endif
    }

    std::error_code replace_file(const std::filesystem::path& replacement, const std::filesystem::path& replaced) {
        std::error_code ec;
#ifdef _WIN32
        if (ReplaceFileW(replaced.c_str(), replacement.c_str(), nullptr,
                         REPLACEFILE_IGNORE_MERGE_ERRORS | REPLACEFILE_IGNORE_ACL_ERRORS, nullptr, nullptr)) {
            return ec;
        }
#endif
        fs::rename(replacement, replaced, ec);
        return ec;
    }

    bool is_skipped_folder(const std::filesystem::path& dir) {
        const auto name = dir.filename().u8string();
        for (const std::u8string_view skipped : {u8".git", u8".svn", u8".hg", u8".bzr", u8".yarn", u8".pnpm-store",
                                                 u8"_cacache", u8"__pycache__"}) {
            if (name == skipped) return true;
        }
        if (name != u8".cache" && name != u8".pnpm") return false;
        return dir.parent_path().filename().u8string() == u8"node_modules";
    }

} // namespace chisel

