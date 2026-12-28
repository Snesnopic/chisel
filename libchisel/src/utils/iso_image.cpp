//
// Created by Giuseppe Francione on 28/12/26.
//

#include "iso_image.hpp"
#include "file_utils.hpp"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <functional>
#include <set>
#include <string_view>
#include <utility>
#include <vector>

namespace chisel {

namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kSector = 2048;
constexpr std::uint32_t kFirstDescriptor = 16;
constexpr std::uint32_t kMaxDescriptors = 64;
constexpr std::size_t kMaxFolderBytes = 64 * 1024 * 1024;
constexpr std::size_t kRootRecord = 156;
constexpr std::size_t kRecordDate = 18;
constexpr std::size_t kDateSize = 7;

enum DescriptorType : std::uint8_t { kBoot = 0, kPrimary = 1, kSupplementary = 2, kPartition = 3, kTerminator = 255 };

using Sector = std::array<std::uint8_t, kSector>;

bool read_at(std::istream& in, const std::uint64_t at, std::uint8_t* to, const std::size_t size) {
    in.clear();
    in.seekg(static_cast<std::streamoff>(at));
    return static_cast<bool>(in.read(reinterpret_cast<char*>(to), static_cast<std::streamsize>(size)));
}

bool all_zero(const std::uint8_t* data, const std::size_t size) {
    return std::all_of(data, data + size, [](const std::uint8_t b) { return b == 0; });
}

bool is_descriptor(const Sector& s) {
    return std::memcmp(s.data() + 1, "CD001", 5) == 0;
}

// the records named 0 and 1 are the folder's own and its parent's
bool is_folder_itself(const std::uint8_t* record) {
    return record[32] == 1 && record[33] <= 1;
}

bool is_joliet(const Sector& s) {
    return s[0] == kSupplementary && s[88] == '%' && s[89] == '/' && (s[90] == '@' || s[90] == 'C' || s[90] == 'E');
}

/**
 * @brief Goes through the records of every folder under @p root.
 * @param visit Given where a record is in the file and its bytes; a text it returns ends the walk.
 * @return That text or what is wrong with the folders, empty at the end of a whole walk.
 */
std::string walk_folders(std::istream& in, const std::uint8_t* root,
                         const std::function<std::string(std::uint64_t, const std::uint8_t*)>& visit) {
    struct Folder {
        std::uint32_t sector;
        std::uint32_t size;
    };
    std::vector<Folder> folders{{read_le32(root + 2), read_le32(root + 10)}};
    std::set<std::uint32_t> seen{folders.front().sector};
    std::vector<std::uint8_t> data;
    for (std::size_t f = 0; f < folders.size(); ++f) {
        const Folder folder = folders[f];
        if (folder.size > kMaxFolderBytes) return "a folder of unlikely size";
        data.resize(folder.size);
        if (!read_at(in, std::uint64_t{folder.sector} * kSector, data.data(), data.size())) return "a folder out of the file";
        for (std::size_t at = 0; at < data.size();) {
            const std::uint8_t length = data[at];
            // records don't cross sectors, zeros fill what is left
            if (length == 0) {
                at = (at / kSector + 1) * kSector;
                continue;
            }
            if (length < 34 || at + length > data.size()) return "a damaged folder";
            const std::uint8_t* r = data.data() + at;
            if (auto end = visit(std::uint64_t{folder.sector} * kSector + at, r); !end.empty()) return end;
            at += length;
            if (is_folder_itself(r)) continue;
            if (const std::uint32_t sector = read_le32(r + 2); (r[25] & 0x02) && seen.insert(sector).second) {
                folders.push_back({sector, read_le32(r + 10)});
            }
        }
    }
    return {};
}

// a name like FOLDER or FILE.TXT;1, of a file in one piece
bool is_dos_name(const std::uint8_t* record) {
    std::string_view name(reinterpret_cast<const char*>(record + 33), record[32]);
    name = name.substr(0, name.find(';'));
    const auto dot = std::min(name.find('.'), name.size());
    return dot <= 8 && name.size() - dot <= 4 && (record[25] & 0x80) == 0;
}

/**
 * @brief Tells whether the folders under @p root hold records that an extraction doesn't carry.
 * @param dos_names Set to false when a name is longer than DOS allows.
 */
std::string special_records(std::istream& in, const std::uint8_t* root, bool& dos_names) {
    return walk_folders(in, root, [&dos_names](std::uint64_t, const std::uint8_t* r) -> std::string {
        if (is_folder_itself(r)) return {};
        if (33u + r[32] > r[0]) return "a damaged folder";
        dos_names = dos_names && is_dos_name(r);
        if (r[25] & 0x01) return "hidden files";
        if (r[25] & 0x04) return "associated files";
        if ((r[25] & 0x18) != 0 || r[1] != 0) return "extended attributes";
        if (r[26] != 0 || r[27] != 0) return "interleaved files";
        return {};
    });
}

/**
 * @brief Finds where the records that stand for a folder and its parent hold @p date.
 */
std::vector<std::uint64_t> folder_dates(std::istream& in, const std::uint8_t* root, const std::uint8_t* date) {
    std::vector<std::uint64_t> found;
    walk_folders(in, root, [&](const std::uint64_t at, const std::uint8_t* r) -> std::string {
        if (!is_folder_itself(r)) return {};
        const auto check = [&](const std::size_t offset) {
            if (std::memcmp(r + offset, date, kDateSize) == 0) found.push_back(at + offset);
        };
        check(kRecordDate);
        // the rock ridge fields after the name; TF holds the same dates again
        for (std::size_t field = 34; field + 5 <= r[0] && r[field + 2] >= 5 && field + r[field + 2] <= r[0]; field += r[field + 2]) {
            if (r[field] != 'T' || r[field + 1] != 'F' || (r[field + 4] & 0x80)) continue;
            for (std::size_t stamp = field + 5; stamp + kDateSize <= field + r[field + 2]; stamp += kDateSize) check(stamp);
        }
        return {};
    });
    return found;
}

} // namespace

IsoImage inspect_iso(const fs::path& image) {
    IsoImage result;
    const auto obstacle = [&result](const char* what) {
        result.obstacle = what;
        return result;
    };

    std::ifstream in(image, std::ios::binary);
    std::error_code ec;
    const std::uint64_t file_size = fs::file_size(image, ec);
    std::vector<std::uint8_t> system_area(std::size_t{kFirstDescriptor} * kSector);
    if (ec || !in || !read_at(in, 0, system_area.data(), system_area.size())) return obstacle("no volume");
    if (!all_zero(system_area.data(), system_area.size())) return obstacle("boot code or console data before the volume");

    Sector primary{};
    bool has_primary = false;
    std::uint32_t at = kFirstDescriptor;
    for (;; ++at) {
        Sector s{};
        if (at == kFirstDescriptor + kMaxDescriptors || !read_at(in, std::uint64_t{at} * kSector, s.data(), s.size()) || !is_descriptor(s)) {
            return obstacle("no volume that chisel can read");
        }
        if (s[0] == kTerminator) break;
        if (s[0] == kBoot) return obstacle("a boot record");
        if (s[0] == kPartition) return obstacle("a volume partition");
        if (s[0] == kSupplementary) {
            if (!is_joliet(s) || result.joliet) return obstacle("a second tree of names");
            result.joliet = true;
        } else if (s[0] == kPrimary) {
            if (has_primary) continue;
            has_primary = true;
            primary = s;
        } else {
            return obstacle("an unknown volume descriptor");
        }
        // the area for applications, blanks in some
        if (std::any_of(s.begin() + 883, s.begin() + 1395, [](const std::uint8_t b) { return b != 0 && b != ' '; })) {
            return obstacle("application data in the volume");
        }
    }
    if (!has_primary) return obstacle("no volume that chisel can read");

    // the descriptors of udf follow those of iso 9660
    for (std::uint32_t k = 1; k <= 16; ++k) {
        std::array<std::uint8_t, 6> id{};
        if (!read_at(in, std::uint64_t{at + k} * kSector, id.data(), id.size())) break;
        if (std::memcmp(id.data() + 1, "BEA01", 5) == 0 || std::memcmp(id.data() + 1, "NSR0", 4) == 0) return obstacle("a UDF volume");
    }

    const std::uint64_t volume_end = std::uint64_t{read_le32(primary.data() + 80)} * kSector;
    std::vector<std::uint8_t> tail(1024 * 1024);
    for (std::uint64_t pos = volume_end; pos < file_size; pos += tail.size()) {
        const auto size = static_cast<std::size_t>(std::min<std::uint64_t>(tail.size(), file_size - pos));
        if (!read_at(in, pos, tail.data(), size) || !all_zero(tail.data(), size)) return obstacle("data after the volume");
    }

    result.obstacle = special_records(in, primary.data() + kRootRecord, result.dos_names);
    return result;
}

bool copy_iso_labels(const fs::path& source, const fs::path& rebuilt) {
    // system and volume names; the root folder's date; the other names, up to the four dates
    constexpr std::array<std::array<std::ptrdiff_t, 2>, 3> kRanges{{
        {8, 72}, {kRootRecord + kRecordDate, kRootRecord + kRecordDate + kDateSize}, {190, 881}}};

    std::ifstream in(source, std::ios::binary);
    std::fstream out(rebuilt, std::ios::binary | std::ios::in | std::ios::out);
    if (!in || !out) return false;
    std::vector<Sector> labels;
    for (std::uint32_t at = kFirstDescriptor; at < kFirstDescriptor + kMaxDescriptors; ++at) {
        Sector s{};
        if (!read_at(in, std::uint64_t{at} * kSector, s.data(), s.size()) || !is_descriptor(s) || s[0] == kTerminator) break;
        labels.push_back(s);
    }
    for (std::uint32_t at = kFirstDescriptor; at < kFirstDescriptor + kMaxDescriptors; ++at) {
        Sector s{};
        out.seekg(static_cast<std::streamoff>(at) * kSector);
        if (!out.read(reinterpret_cast<char*>(s.data()), kSector) || !is_descriptor(s)) return false;
        if (s[0] == kTerminator) {
            // libarchive's note on itself and the time comes next
            const Sector blank{};
            if (!read_at(out, (std::uint64_t{at} + 1) * kSector, s.data(), s.size())) return false;
            const bool note = std::memcmp(s.data(), "INFO ", 5) == 0;
            out.seekp((static_cast<std::streamoff>(at) + 1) * kSector);
            if (note && !out.write(reinterpret_cast<const char*>(blank.data()), kSector)) return false;
            break;
        }
        const auto from = std::ranges::find_if(labels, [&s](const Sector& l) { return l[0] == s[0]; });
        if (from == labels.end()) return false;
        const std::uint8_t* root = s.data() + kRootRecord;
        const auto dates = folder_dates(out, root, root + kRecordDate);
        for (const auto& [begin, end] : kRanges) std::copy(from->begin() + begin, from->begin() + end, s.begin() + begin);
        out.seekp(static_cast<std::streamoff>(at) * kSector);
        if (!out.write(reinterpret_cast<const char*>(s.data()), kSector)) return false;
        for (const std::uint64_t date : dates) {
            out.seekp(static_cast<std::streamoff>(date));
            if (!out.write(reinterpret_cast<const char*>(root + kRecordDate), kDateSize)) return false;
        }
    }
    out.close();
    return !out.fail();
}

} // namespace chisel
