#include "../../include/cfbf_structure.hpp"
#include "../../include/file_utils.hpp"
#include <algorithm>
#include <array>
#include <fstream>
#include <stdexcept>

namespace chisel::cfbf {

namespace {

constexpr std::uint32_t kNoStream = 0xFFFFFFFFu;
constexpr std::uint32_t kEndOfChain = 0xFFFFFFFEu;
constexpr std::size_t kEntrySize = 128;
constexpr std::size_t kHeaderDifat = 109;

[[noreturn]] void damaged(const std::string& why) {
    throw std::runtime_error("cfbf: " + why);
}

class CompoundFile {
public:
    explicit CompoundFile(const std::filesystem::path& path) : in_(path, std::ios::binary) {
        if (!in_) damaged("cannot open the file");
        std::error_code ec;
        size_ = std::filesystem::file_size(path, ec);
        if (ec) damaged("cannot read the file size");
        read_at(0, header_.data(), header_.size());
        static constexpr std::array<std::uint8_t, 8> kMagic = {0xD0, 0xCF, 0x11, 0xE0, 0xA1, 0xB1, 0x1A, 0xE1};
        if (!std::equal(kMagic.begin(), kMagic.end(), header_.begin())) damaged("no compound file signature");
        if (read_le16(header_.data() + 28) != 0xFFFE) damaged("unknown byte order mark");
        major_ = read_le16(header_.data() + 26);
        const auto shift = read_le16(header_.data() + 30);
        if (!(major_ == 3 && shift == 9) && !(major_ == 4 && shift == 12)) damaged("unsupported version or sector size");
        sector_size_ = std::size_t{1} << shift;
        // only whole sectors after the header's own count
        sectors_ = size_ / sector_size_ - 1;
        read_fat_sectors();
    }

    std::vector<std::uint8_t> directory() {
        std::vector<std::uint8_t> bytes;
        std::uint32_t sector = read_le32(header_.data() + 48);
        for (std::uint64_t steps = 0; sector != kEndOfChain; ++steps) {
            if (steps >= sectors_) damaged("directory chain loops");
            const auto at = bytes.size();
            bytes.resize(at + sector_size_);
            read_at(offset(sector), bytes.data() + at, sector_size_);
            sector = next(sector);
        }
        return bytes;
    }

    [[nodiscard]] int major() const { return major_; }

private:
    void read_at(const std::uint64_t at, std::uint8_t* out, const std::size_t n) {
        if (at > size_ || n > size_ - at) damaged("structure past the end of the file");
        in_.seekg(static_cast<std::streamoff>(at));
        in_.read(reinterpret_cast<char*>(out), static_cast<std::streamsize>(n));
        if (!in_) damaged("read error");
    }

    [[nodiscard]] std::uint64_t offset(const std::uint32_t sector) const {
        if (sector >= sectors_) damaged("sector past the end of the file");
        return (std::uint64_t{sector} + 1) * sector_size_;
    }

    void read_fat_sectors() {
        const std::uint32_t count = read_le32(header_.data() + 44);
        if (count > sectors_) damaged("more FAT sectors than the file holds");
        for (std::size_t i = 0; i < kHeaderDifat && fat_sectors_.size() < count; ++i) {
            fat_sectors_.push_back(read_le32(header_.data() + 76 + 4 * i));
        }
        const std::size_t per_sector = sector_size_ / 4 - 1;
        std::vector<std::uint8_t> block(sector_size_);
        std::uint32_t sector = read_le32(header_.data() + 68);
        for (std::uint64_t steps = 0; fat_sectors_.size() < count; ++steps) {
            if (steps >= sectors_) damaged("DIFAT chain loops");
            read_at(offset(sector), block.data(), block.size());
            for (std::size_t i = 0; i < per_sector && fat_sectors_.size() < count; ++i) {
                fat_sectors_.push_back(read_le32(block.data() + 4 * i));
            }
            sector = read_le32(block.data() + 4 * per_sector);
        }
    }

    std::uint32_t next(const std::uint32_t sector) {
        const std::size_t per_sector = sector_size_ / 4;
        const std::size_t index = sector / per_sector;
        if (index >= fat_sectors_.size()) damaged("chain beyond the FAT");
        std::array<std::uint8_t, 4> value{};
        read_at(offset(fat_sectors_[index]) + (sector % per_sector) * 4, value.data(), value.size());
        return read_le32(value.data());
    }

    std::ifstream in_;
    std::uint64_t size_ = 0;
    std::array<std::uint8_t, 512> header_{};
    int major_ = 3;
    std::size_t sector_size_ = 512;
    std::uint64_t sectors_ = 0;
    std::vector<std::uint32_t> fat_sectors_;
};

std::u16string entry_name(const std::uint8_t* entry) {
    const auto bytes = read_le16(entry + 64);
    if (bytes < 4 || bytes > 64 || bytes % 2 != 0) damaged("directory entry name of a bad length");
    const std::size_t chars = bytes / 2u - 1;
    std::u16string name;
    for (std::size_t i = 0; i < chars; ++i) {
        const auto c = read_le16(entry + 2 * i);
        if (c == 0) damaged("NUL inside a directory entry name");
        name.push_back(static_cast<char16_t>(c));
    }
    if (read_le16(entry + 2 * chars) != 0) damaged("directory entry name without its terminator");
    return name;
}

}

std::vector<Entry> read_directory(const std::filesystem::path& file) {
    CompoundFile compound(file);
    const auto directory = compound.directory();
    const std::size_t count = directory.size() / kEntrySize;
    if (count == 0 || directory[66] != 5) damaged("no root entry");

    std::vector<Entry> entries;
    std::vector<bool> seen(count);
    seen[0] = true;
    // each storage's path, by index, so pending siblings share it
    std::vector<std::vector<std::u16string>> paths{{}};
    struct Pending {
        std::uint32_t node;
        std::size_t path;
    };
    std::vector<Pending> pending;
    if (const auto child = read_le32(directory.data() + 76); child != kNoStream) pending.push_back({child, 0});
    while (!pending.empty()) {
        const auto [node, path] = pending.back();
        pending.pop_back();
        if (node >= count) damaged("directory entry out of range");
        if (seen[node]) damaged("directory entry referenced twice");
        seen[node] = true;
        const std::uint8_t* raw = directory.data() + std::size_t{node} * kEntrySize;
        const auto type = raw[66];
        if (type != 1 && type != 2) damaged("directory entry that is neither a stream nor a storage");
        for (const std::size_t link : {68u, 72u}) {
            if (const auto sibling = read_le32(raw + link); sibling != kNoStream) pending.push_back({sibling, path});
        }
        Entry entry;
        entry.path = paths[path];
        entry.path.push_back(entry_name(raw));
        entry.storage = type == 1;
        if (!entry.storage) {
            // version 3 files may leave garbage in the size's high half
            entry.size = compound.major() == 3 ? read_le32(raw + 120) : read_le64(raw + 120);
        } else if (const auto child = read_le32(raw + 76); child != kNoStream) {
            paths.push_back(entry.path);
            pending.push_back({child, paths.size() - 1});
        }
        entries.push_back(std::move(entry));
    }
    std::sort(entries.begin(), entries.end());
    return entries;
}

}
