//
// Created by Giuseppe Francione on 01/01/27.
//

#include "../../include/tar_rewriter.hpp"
#include "../../include/archive_manifest.hpp"
#include "../../include/file_utils.hpp"
#include "../../include/thread_pool.hpp"
#include <archive.h>
#include <archive_entry.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace chisel {

namespace fs = std::filesystem;

namespace tar {

constexpr std::size_t kBlock = 512;
constexpr std::size_t kChunk = 1 << 20;
// pax headers and long names: anything bigger is damage
constexpr std::uint64_t kMaxRecords = 64 << 20;

using Block = std::array<std::uint8_t, kBlock>;

struct Field {
    std::size_t at;
    std::size_t size;
};
constexpr Field kSize{.at=124, .size=12};
constexpr Field kChecksum{.at=148, .size=8};
constexpr std::size_t kType = 156;

static std::uint64_t padded(const std::uint64_t size) { return (size + kBlock - 1) / kBlock * kBlock; }

static bool read_at(std::ifstream& in, const std::uint64_t at, void* out, const std::size_t n) {
    in.clear();
    in.seekg(static_cast<std::streamoff>(at));
    in.read(static_cast<char*>(out), static_cast<std::streamsize>(n));
    return static_cast<std::size_t>(in.gcount()) == n;
}

static bool is_zero(const std::span<const std::uint8_t> bytes) {
    return std::ranges::all_of(bytes, [](const std::uint8_t b) { return b == 0; });
}

// octal text, or a big-endian binary number marked by the first byte's high bit
static std::optional<std::uint64_t> number(const Block& header, const Field field) {
    const auto bytes = std::span(header).subspan(field.at, field.size);
    std::uint64_t value = 0;
    if (bytes[0] & 0x80) {
        if (bytes[0] != 0x80) return std::nullopt;
        for (const std::uint8_t b : bytes.subspan(1)) {
            if (value >> 55) return std::nullopt;
            value = value << 8 | b;
        }
        return value;
    }
    std::size_t i = 0;
    while (i < bytes.size() && bytes[i] == ' ') ++i;
    for (; i < bytes.size() && bytes[i] >= '0' && bytes[i] <= '7'; ++i) value = value << 3 | (bytes[i] - '0');
    if (i < bytes.size() && bytes[i] != 0 && bytes[i] != ' ') return std::nullopt;
    return value;
}

// writes a number the way the field had it: binary or octal, with the same padding and end
static bool set_number(Block& header, const Field field, std::uint64_t value) {
    const auto bytes = std::span(header).subspan(field.at, field.size);
    if (bytes[0] & 0x80) {
        for (std::size_t i = bytes.size(); i-- > 1; value >>= 8) bytes[i] = static_cast<std::uint8_t>(value);
        return value == 0;
    }
    std::size_t end = 0;
    while (end < bytes.size() && bytes[end] == ' ') ++end;
    while (end < bytes.size() && bytes[end] >= '0' && bytes[end] <= '7') ++end;
    std::size_t i = end;
    for (; i > 0 && value > 0; value >>= 3) bytes[--i] = static_cast<std::uint8_t>('0' + (value & 7));
    while (i-- > 0) {
        if (bytes[i] != ' ' || i + 1 == end) bytes[i] = '0';
    }
    return end > 0 && value == 0;
}

// some old tars added the bytes up as signed
static std::uint64_t checksum(const Block& header, const bool as_signed) {
    std::int64_t sum = 0;
    for (std::size_t i = 0; i < kBlock; ++i) {
        const std::uint8_t b = i >= kChecksum.at && i < kChecksum.at + kChecksum.size ? ' ' : header[i];
        sum += as_signed ? static_cast<std::int8_t>(b) : b;
    }
    return static_cast<std::uint64_t>(sum);
}

static bool has_checksum(const Block& header) {
    const auto stored = number(header, kChecksum);
    return stored && *stored != 0 && (*stored == checksum(header, false) || *stored == checksum(header, true));
}

static bool set_size(Block& header, const std::uint64_t size) {
    const bool as_signed = number(header, kChecksum) != checksum(header, false);
    return set_number(header, kSize, size) && set_number(header, kChecksum, checksum(header, as_signed));
}

struct Record {
    std::string key;
    std::string value;
    std::string raw;
};

// "length key=value\n", the length counting itself
static std::optional<std::vector<Record>> pax_records(const std::string_view body) {
    std::vector<Record> records;
    for (std::size_t at = 0; at < body.size();) {
        std::size_t length = 0;
        std::size_t i = at;
        for (; i < body.size() && body[i] >= '0' && body[i] <= '9'; ++i) {
            length = length * 10 + static_cast<std::size_t>(body[i] - '0');
            if (length > body.size()) return std::nullopt;
        }
        if (i == at || i == body.size() || body[i] != ' ' || length < i - at + 3 || length > body.size() - at) return std::nullopt;
        const std::string_view raw = body.substr(at, length);
        const std::string_view pair = raw.substr(i - at + 1);
        const auto equals = pair.find('=');
        if (equals == std::string_view::npos || equals == 0 || pair.back() != '\n') return std::nullopt;
        records.push_back({.key=std::string(pair.substr(0, equals)),
                           .value=std::string(pair.substr(equals + 1, pair.size() - equals - 2)), .raw=std::string(raw)});
        at += length;
    }
    return records;
}

static std::string pax_record(const std::string_view key, const std::string& value) {
    const std::size_t rest = key.size() + value.size() + 3;
    std::size_t length = rest + 1;
    while (rest + std::to_string(length).size() != length) length = rest + std::to_string(length).size();
    return std::to_string(length).append(" ").append(key).append("=").append(value).append("\n");
}

static std::optional<std::uint64_t> decimal(const std::string& text) {
    if (text.empty() || text.size() > 18 || !std::ranges::all_of(text, [](const char c) { return c >= '0' && c <= '9'; })) {
        return std::nullopt;
    }
    return std::stoull(text);
}

// maps of sparse files, and checksums and signatures of the content, which chisel can't write anew
static bool depends_on_content(const std::string& key) {
    const std::string lower = to_lower_copy(key);
    constexpr std::array<std::string_view, 10> kWords = {"gnu.sparse", "schily.realsize", "sun.holesdata", "security.ima",
                                                         "checksum", "digest", "sha1", "sha256", "sha512", "md5"};
    return std::ranges::any_of(kWords, [&lower](const std::string_view word) { return lower.find(word) != std::string::npos; });
}

static std::string text(const Block& header, const std::size_t at, const std::size_t n) {
    const auto* s = reinterpret_cast<const char*>(header.data() + at);
    return {s, std::find(s, s + n, '\0')};
}

static std::string stored_name(const Block& header) {
    std::string name = text(header, 0, 100);
    // a gnu header has times where a posix one has the start of a long name
    if (std::memcmp(&header[257], "ustar\0", 6) != 0) return name;
    const std::string prefix = text(header, 345, 155);
    return prefix.empty() ? name : prefix + "/" + name;
}

struct Reader {
    std::ifstream in;
    std::uint64_t size;

    // whether a header or the end of the archive stands at an offset
    bool header_or_end(const std::uint64_t at) {
        if (at == size) return true;
        Block block{};
        return at < size && size - at >= kBlock && read_at(in, at, block.data(), kBlock) && (is_zero(block) || has_checksum(block));
    }

    bool zeros_from(std::uint64_t at) {
        std::vector<std::uint8_t> buffer(kChunk);
        while (at < size) {
            check_stop();
            const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(size - at, buffer.size()));
            if (!read_at(in, at, buffer.data(), n) || !is_zero(std::span(buffer).first(n))) return false;
            at += n;
        }
        return true;
    }
};

// container images and virtual appliances refuse a file that no longer has its hash
static bool lists_hashes(const std::vector<TarEntry>& entries) {
    bool oci = false, docker = false, layers = false, appliance = false, hashes = false;
    for (const auto& entry : entries) {
        std::string name = to_lower_copy(entry.name);
        if (name.starts_with("./")) name.erase(0, 2);
        const bool top = name.find('/') == std::string::npos;
        oci |= name == "oci-layout" || name.starts_with("blobs/sha256/");
        docker |= name == "manifest.json";
        layers |= name.ends_with("/layer.tar") || (top && name.size() >= 64 && name.ends_with(".tar"));
        appliance |= top && name.ends_with(".ovf");
        hashes |= top && name.ends_with(".mf");
    }
    return oci || (docker && layers) || (appliance && hashes);
}

static std::optional<TarManifest> read_layout(const fs::path& input, std::string& why) {
    std::error_code ec;
    TarManifest m;
    m.source = input;
    Reader r{.in=std::ifstream(input, std::ios::binary), .size=fs::file_size(input, ec)};
    const auto fail = [&why](const char* reason) {
        why = reason;
        return std::nullopt;
    };
    if (ec || !r.in) return fail("can't be read");
    for (std::uint64_t at = 0;;) {
        check_stop();
        TarEntry entry;
        entry.at = at;
        entry.extractable = true;
        std::optional<std::uint64_t> pax_size;
        std::string long_name;
        std::size_t pax_headers = 0;
        Block header{};
        bool ended = false;
        for (;;) {
            ended = at == r.size;
            if (ended) break;
            if (r.size - at < kBlock || !read_at(r.in, at, header.data(), kBlock)) return fail("ends early");
            ended = is_zero(header);
            if (ended) break;
            if (!has_checksum(header)) return fail("a header's checksum is wrong");
            const char type = static_cast<char>(header[kType]);
            if (std::string_view("xXgLKVA").find(type) == std::string_view::npos) break;

            const auto size = number(header, kSize);
            if (!size || *size > r.size) return fail("a header's size is wrong");
            const std::uint64_t next = at + kBlock + padded(*size);
            if (next > r.size) return fail("ends early");
            const bool pax = type == 'x' || type == 'X' || type == 'g';
            if (pax || type == 'L') {
                if (*size > kMaxRecords) return fail("a header's size is wrong");
                std::string body(static_cast<std::size_t>(*size), '\0');
                if (!read_at(r.in, at + kBlock, body.data(), body.size())) return fail("ends early");
                if (!pax) long_name.assign(body.c_str());
                const auto records = pax ? pax_records(body) : std::vector<Record>{};
                if (!records) return fail("a pax header is damaged");
                pax_headers += pax && type != 'g';
                for (const auto& record : *records) {
                    if (type == 'g') {
                        if (record.key == "size" || record.key.starts_with("GNU.sparse")) return fail("its global headers set sizes");
                        continue;
                    }
                    if (record.key == "path") long_name = record.value;
                    if (depends_on_content(record.key)) entry.extractable = false;
                    if (record.key != "size") continue;
                    const auto value = decimal(record.value);
                    if (!value || pax_size) return fail("a pax size is ambiguous");
                    pax_size = value;
                }
            }
            at = next;
        }
        if (ended) break;

        const char type = static_cast<char>(header[kType]);
        if (type == 'M') return fail("one volume of several");
        const auto size = pax_size ? pax_size : number(header, kSize);
        if (!size || *size > r.size) return fail("a size is wrong");
        entry.size = *size;
        entry.name = long_name.empty() ? stored_name(header) : std::move(long_name);
        entry.data_at = at + kBlock;
        if (type == 'S') {
            // the map of an old gnu sparse file goes on in blocks of its own
            for (bool more = header[482] != 0; more;) {
                Block map{};
                if (r.size - entry.data_at < kBlock || !read_at(r.in, entry.data_at, map.data(), kBlock)) return fail("ends early");
                entry.data_at += kBlock;
                more = map[504] != 0;
            }
        } else if (((type >= '1' && type <= '6') || entry.name.ends_with('/')) && entry.size != 0) {
            // tars disagree on whether a size there means data
            const bool without = r.header_or_end(entry.data_at);
            if (without == r.header_or_end(entry.end())) return fail("a link or folder with an ambiguous size");
            if (without) entry.size = 0;
        }
        if (entry.end() > r.size) return fail("ends early");
        entry.extractable = entry.extractable && (type == '0' || type == '\0' || type == '7') && entry.size > 0 &&
                            !entry.name.ends_with('/') && pax_headers <= 1;
        at = entry.end();
        m.end_at = at;
        m.entries.push_back(std::move(entry));
    }
    if (m.entries.empty()) return fail("no entries");
    // the rest is padding to the size of a tape record
    m.tail = r.size - m.end_at;
    if (m.tail > 2 * kBlock && r.zeros_from(m.end_at)) m.tail = 2 * kBlock;
    return m;
}

// neighbours that are together worth opening the files for
static std::vector<std::span<TarEntry* const>> runs_of(const std::span<TarEntry* const> entries) {
    std::vector<std::span<TarEntry* const>> runs;
    for (std::size_t from = 0; from < entries.size();) {
        std::size_t to = from;
        std::uint64_t bytes = 0;
        while (to < entries.size() && to - from < 16 && bytes < kChunk) bytes += entries[to++]->size;
        runs.push_back(entries.subspan(from, to - from));
        from = to;
    }
    return runs;
}

struct Output {
    std::ofstream out;
    std::vector<char> buffer = std::vector<char>(kChunk);

    bool copy(std::ifstream& in, const std::uint64_t from, std::uint64_t n) {
        in.clear();
        in.seekg(static_cast<std::streamoff>(from));
        while (n > 0) {
            check_stop();
            const auto step = static_cast<std::streamsize>(std::min<std::uint64_t>(n, buffer.size()));
            if (!in.read(buffer.data(), step)) return false;
            out.write(buffer.data(), step);
            n -= static_cast<std::uint64_t>(step);
        }
        return static_cast<bool>(out);
    }

    void put(const std::span<const std::uint8_t> bytes) {
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
};

// goes through an entry's headers: part(header, records) for each one, records being empty but for an entry's pax header
template <typename Part>
static bool each_header(const std::span<const std::uint8_t> chain, Part&& part) {
    for (std::size_t at = 0; at < chain.size();) {
        Block header{};
        if (chain.size() - at < kBlock) return false;
        std::ranges::copy(chain.subspan(at, kBlock), header.begin());
        at += kBlock;
        const bool own = at == chain.size();
        const std::uint64_t size = own ? 0 : number(header, kSize).value_or(0);
        if (size > chain.size() - at) return false;
        const auto body = chain.subspan(at, static_cast<std::size_t>(size));
        const bool pax = !own && (header[kType] == 'x' || header[kType] == 'X');
        const auto records = pax ? pax_records({reinterpret_cast<const char*>(body.data()), body.size()}) : std::vector<Record>{};
        if (!records || !part(header, *records, chain.subspan(at, static_cast<std::size_t>(padded(size))), own)) return false;
        at += static_cast<std::size_t>(padded(size));
    }
    return true;
}

// an entry's headers with another size; nullopt when a field can't take it
static std::optional<std::vector<std::uint8_t>> with_size(const std::vector<std::uint8_t>& chain, const std::uint64_t old_size,
                                                          const std::uint64_t new_size) {
    std::vector<std::uint8_t> out;
    out.reserve(chain.size());
    bool pax_size = false;
    const auto part = [&](Block& header, const std::vector<Record>& records, const std::span<const std::uint8_t> body, const bool own) {
        if (own) {
            // with a pax size, a header may hold another number that nobody reads
            if ((!pax_size || number(header, kSize) == old_size) && !set_size(header, new_size)) return false;
            out.insert(out.end(), header.begin(), header.end());
            return true;
        }
        if (std::ranges::none_of(records, [](const Record& record) { return record.key == "size"; })) {
            out.insert(out.end(), header.begin(), header.end());
            out.insert(out.end(), body.begin(), body.end());
            return true;
        }
        pax_size = true;
        std::string changed;
        for (const auto& record : records) changed += record.key == "size" ? pax_record("size", std::to_string(new_size)) : record.raw;
        if (!set_size(header, changed.size())) return false;
        changed.resize(static_cast<std::size_t>(padded(changed.size())));
        out.insert(out.end(), header.begin(), header.end());
        out.insert(out.end(), changed.begin(), changed.end());
        return true;
    };
    return each_header(chain, part) ? std::optional{std::move(out)} : std::nullopt;
}

// an entry's headers without sizes and checksums, to compare the rest
static std::vector<std::uint8_t> without_size(const std::vector<std::uint8_t>& chain) {
    std::vector<std::uint8_t> out;
    const auto part = [&out](Block& header, const std::vector<Record>& records, const std::span<const std::uint8_t> body, bool) {
        for (const Field field : {kSize, kChecksum}) std::ranges::fill(std::span(header).subspan(field.at, field.size), std::uint8_t{0});
        out.insert(out.end(), header.begin(), header.end());
        for (const auto& record : records) {
            if (record.key != "size") out.insert(out.end(), record.raw.begin(), record.raw.end());
        }
        if (records.empty()) out.insert(out.end(), body.begin(), body.end());
        return true;
    };
    if (!each_header(chain, part)) out.clear();
    return out;
}

// what the tar becomes: each entry's size, and whether its data comes from its file
struct Plan {
    std::vector<std::uint64_t> sizes;
    std::vector<bool> changed;
};

static Plan plan_of(const TarManifest& m) {
    Plan plan;
    for (const auto& entry : m.entries) {
        std::error_code ec;
        const std::uint64_t size = entry.data.empty() ? entry.size : fs::file_size(entry.data, ec);
        const bool changed = !entry.data.empty() && !ec && size > 0 && size < entry.size;
        plan.sizes.push_back(changed ? size : entry.size);
        plan.changed.push_back(changed);
    }
    return plan;
}

static std::string write(const TarManifest& m, const Plan& plan, const fs::path& output) {
    std::ifstream in(m.source, std::ios::binary);
    Output out{.out=std::ofstream(output, std::ios::binary | std::ios::trunc)};
    if (!in || !out.out) return "can't open " + (in ? output : m.source).string();
    std::uint64_t copied_to = 0;
    for (std::size_t i = 0; i < m.entries.size(); ++i) {
        if (!plan.changed[i]) continue;
        const TarEntry& entry = m.entries[i];
        if (!out.copy(in, copied_to, entry.at - copied_to)) return "can't copy entries";
        std::vector<std::uint8_t> chain(static_cast<std::size_t>(entry.data_at - entry.at));
        if (!read_at(in, entry.at, chain.data(), chain.size())) return "can't read headers";
        const auto headers = with_size(chain, entry.size, plan.sizes[i]);
        if (!headers) return "can't write the size of " + entry.name;
        out.put(*headers);
        std::ifstream data(entry.data, std::ios::binary);
        if (!data || !out.copy(data, 0, plan.sizes[i])) return "can't copy " + entry.data.string();
        constexpr Block kZeros{};
        out.put(std::span(kZeros).first(static_cast<std::size_t>(padded(plan.sizes[i]) - plan.sizes[i])));
        copied_to = entry.end();
    }
    if (!out.copy(in, copied_to, m.end_at + m.tail - copied_to)) return "can't copy entries";
    out.out.close();
    return out.out ? "" : "can't write " + output.string();
}

struct ArchiveReader {
    std::unique_ptr<archive, decltype(&archive_read_free)> a{archive_read_new(), archive_read_free};
    archive_entry* entry = nullptr;
    int status = ARCHIVE_FATAL;

    explicit ArchiveReader(const fs::path& path) {
        if (!a) return;
        archive_read_support_format_tar(a.get());
        archive_read_set_options(a.get(), "tar:!mac-ext");
#ifdef _WIN32
        status = archive_read_open_filename_w(a.get(), path.wstring().c_str(), 1 << 16);
#else
        status = archive_read_open_filename(a.get(), path.string().c_str(), 1 << 16);
#endif
    }
    void next() { status = archive_read_next_header(a.get(), &entry); }
    [[nodiscard]] std::uint64_t position() const { return static_cast<std::uint64_t>(archive_read_header_position(a.get())); }
};

static bool same_entry(archive_entry* a, archive_entry* b) {
    for (const auto text_of : {archive_entry_pathname, archive_entry_symlink, archive_entry_hardlink, archive_entry_uname,
                               archive_entry_gname}) {
        const char *const x = text_of(a), *const y = text_of(b);
        if (x == nullptr || y == nullptr ? x != y : std::strcmp(x, y) != 0) return false;
    }
    return archive_entry_mode(a) == archive_entry_mode(b) && archive_entry_uid(a) == archive_entry_uid(b) &&
           archive_entry_gid(a) == archive_entry_gid(b) && archive_entry_mtime(a) == archive_entry_mtime(b) &&
           archive_entry_mtime_nsec(a) == archive_entry_mtime_nsec(b) && archive_entry_rdev(a) == archive_entry_rdev(b) &&
           archive_entry_xattr_count(a) == archive_entry_xattr_count(b);
}

// another reader must see the same entries, but for the new sizes
static std::string compare_with_libarchive(const TarManifest& m, const Plan& plan, const fs::path& output, const TarManifest& result) {
    ArchiveReader before(m.source), after(output);
    if (before.status != ARCHIVE_OK || after.status != ARCHIVE_OK) return "libarchive can't open it";
    for (std::size_t i = 0;;) {
        check_stop();
        before.next();
        if (before.status < ARCHIVE_WARN) throw DamagedArchive("libarchive: " + archive_error(before.a.get()));
        after.next();
        if (before.status != after.status) return "libarchive reads it differently: " + archive_error(after.a.get());
        if (before.status == ARCHIVE_EOF) return {};
        while (i < result.entries.size() && result.entries[i].at < after.position()) ++i;
        if (i == result.entries.size() || result.entries[i].at != after.position() || m.entries[i].at != before.position()) {
            return "libarchive finds entries elsewhere";
        }
        const la_int64_t size = plan.changed[i] ? static_cast<la_int64_t>(plan.sizes[i]) : archive_entry_size(before.entry);
        if (archive_entry_size(after.entry) != size || !same_entry(before.entry, after.entry)) {
            return m.entries[i].name + ": libarchive reads it differently";
        }
    }
}

static std::string compare(const TarManifest& m, const Plan& plan, const fs::path& output) {
    std::string why;
    const auto result = read_layout(output, why);
    if (!result) return "it doesn't read back: " + why;
    if (result->entries.size() != m.entries.size()) return "different number of entries";
    std::ifstream before(m.source, std::ios::binary), after(output, std::ios::binary);
    for (std::size_t i = 0; i < m.entries.size(); ++i) {
        check_stop();
        const TarEntry& a = m.entries[i];
        const TarEntry& b = result->entries[i];
        if (!plan.changed[i]) {
            if (b.end() - b.at != a.end() - a.at || !same_file_range(m.source, a.at, output, b.at, a.end() - a.at)) {
                return a.name + ": changed although it was to be copied";
            }
            continue;
        }
        std::vector<std::uint8_t> x(static_cast<std::size_t>(a.data_at - a.at)), y(static_cast<std::size_t>(b.data_at - b.at));
        if (!read_at(before, a.at, x.data(), x.size()) || !read_at(after, b.at, y.data(), y.size())) return a.name + ": can't be read";
        if (b.name != a.name || without_size(x).empty() || without_size(x) != without_size(y)) return a.name + ": different headers";
        if (b.size != plan.sizes[i] || !same_file_range(a.data, 0, output, b.data_at, b.size)) return a.name + ": different data";
    }
    if (result->tail != m.tail || !same_file_range(m.source, m.end_at, output, result->end_at, m.tail)) return "different end";
    return compare_with_libarchive(m, plan, output, *result);
}

} // namespace tar

bool starts_with_tar_header(const std::span<const std::uint8_t> data) {
    if (data.size() < tar::kBlock) return false;
    tar::Block header{};
    std::ranges::copy(data.first(tar::kBlock), header.begin());
    return tar::has_checksum(header);
}

std::optional<TarManifest> read_tar_manifest(const fs::path& input, const fs::path& dest_dir, std::string& why) {
    auto m = tar::read_layout(input, why);
    if (!m) return std::nullopt;
    if (tar::lists_hashes(m->entries)) {
        why = "an image that lists its files by hash";
        return std::nullopt;
    }
    ExtractionPaths paths(dest_dir);
    std::vector<TarEntry*> wanted;
    for (auto& entry : m->entries) {
        if (!entry.extractable) continue;
        entry.data = paths.next(entry.name);
        wanted.push_back(&entry);
    }
    paths.create_folders();
    const auto runs = tar::runs_of(wanted);
    run_parallel(runs.size(), [&](const std::size_t run) {
        std::ifstream in(input, std::ios::binary);
        std::vector<char> buffer(tar::kChunk);
        for (TarEntry* const entry : runs[run]) {
            unique_FILE file = create_entry_file(entry->data, entry->name, dest_dir, static_cast<std::size_t>(entry - m->entries.data()));
            bool ok = file != nullptr;
            in.seekg(static_cast<std::streamoff>(entry->data_at));
            for (std::uint64_t left = entry->size; ok && left > 0;) {
                check_stop();
                const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(left, buffer.size()));
                ok = in.read(buffer.data(), static_cast<std::streamsize>(n)) && std::fwrite(buffer.data(), 1, n, file.get()) == n;
                left -= n;
            }
            if (!ok || std::fclose(file.release()) != 0) throw std::runtime_error("can't extract " + entry->name);
        }
    });
    return m;
}

std::vector<fs::path> tar_manifest_files(const TarManifest& manifest) {
    std::vector<fs::path> files;
    for (const auto& entry : manifest.entries) {
        if (!entry.data.empty()) files.push_back(entry.data);
    }
    return files;
}

bool rewrite_tar(const TarManifest& manifest, const fs::path& output) {
    struct Guard {
        const fs::path& path;
        bool keep = false;
        ~Guard() {
            std::error_code ec;
            if (!keep) fs::remove(path, ec);
        }
    } guard{.path=output};
    const tar::Plan plan = tar::plan_of(manifest);
    std::error_code ec;
    if (std::ranges::none_of(plan.changed, std::identity{}) && manifest.end_at + manifest.tail == fs::file_size(manifest.source, ec)) {
        return false;
    }
    std::string problem = tar::write(manifest, plan, output);
    if (problem.empty()) problem = tar::compare(manifest, plan, output);
    if (!problem.empty()) throw std::runtime_error("the rebuilt tar was refused: " + problem);
    guard.keep = true;
    return true;
}

} // namespace chisel
