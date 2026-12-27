#include "../../include/cfbf_structure.hpp"
#include "../../include/file_utils.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <span>
#include <stdexcept>
#include <unordered_map>

namespace chisel::cfbf {

namespace {

constexpr std::uint32_t kNoStream = 0xFFFFFFFFu;
constexpr std::uint32_t kFreeSect = 0xFFFFFFFFu;
constexpr std::uint32_t kEndOfChain = 0xFFFFFFFEu;
constexpr std::uint32_t kFatSect = 0xFFFFFFFDu;
constexpr std::uint32_t kDifSect = 0xFFFFFFFCu;
constexpr std::uint64_t kMaxRegSect = 0xFFFFFFFAu;
constexpr std::size_t kEntrySize = 128;
constexpr std::size_t kHeaderSize = 512;
constexpr std::size_t kHeaderDifat = 109;
constexpr std::size_t kMiniSectorSize = 64;
constexpr std::uint64_t kMiniCutoff = 4096;
// version 3 streams stay at or below 2 GiB
constexpr std::uint64_t kV3MaxStream = 0x80000000u;
constexpr std::uint8_t kStorage = 1;
constexpr std::uint8_t kStream = 2;
constexpr std::uint8_t kRoot = 5;
// clsid, state bits, creation and modification times
constexpr std::size_t kMetadataBegin = 80;
constexpr std::size_t kMetadataEnd = 116;

[[noreturn]] void damaged(const std::string& why) {
    throw std::runtime_error("cfbf: " + why);
}

std::uint64_t ceil_div(const std::uint64_t a, const std::uint64_t b) {
    return (a + b - 1) / b;
}

struct Element {
    std::uint32_t index = 0;
    std::vector<std::u16string> path;
    std::array<std::uint8_t, kEntrySize> raw{};
    std::uint8_t type = 0;
    std::uint64_t size = 0;
    std::uint32_t start = 0;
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
        // sectors that start inside the file, the last one possibly cut short
        sectors_ = size_ > sector_size_ ? ceil_div(size_ - sector_size_, sector_size_) : 0;
        read_fat();
        read_elements();
    }

    [[nodiscard]] const std::vector<Element>& elements() const { return elements_; }
    [[nodiscard]] const std::array<std::uint8_t, kHeaderSize>& header() const { return header_; }

    // hands the stream's bytes to sink in order, in pieces
    void read_stream(const Element& element, const std::function<void(std::span<const std::uint8_t>)>& sink) {
        if (element.size == 0) return;
        if (element.size < kMiniCutoff) {
            load_mini_stream();
            const auto chain = follow(mini_fat_, element.start, ceil_div(element.size, kMiniSectorSize));
            std::uint64_t left = element.size;
            for (const auto mini : chain) {
                const std::uint64_t at = std::uint64_t{mini} * kMiniSectorSize;
                const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(left, kMiniSectorSize));
                if (at > mini_stream_.size() || n > mini_stream_.size() - at) damaged("mini sector past the mini stream");
                sink({mini_stream_.data() + at, n});
                left -= n;
            }
            return;
        }
        if (element.size > size_) damaged("stream larger than the file");
        read_sectors(follow(fat_, element.start, ceil_div(element.size, sector_size_)), element.size, sink);
    }

    std::vector<std::uint8_t> stream(const Element& element) {
        std::vector<std::uint8_t> bytes;
        bytes.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(element.size, size_)));
        read_stream(element, [&](const std::span<const std::uint8_t> piece) { bytes.insert(bytes.end(), piece.begin(), piece.end()); });
        return bytes;
    }

private:
    void read_at(const std::uint64_t at, std::uint8_t* out, const std::size_t n) {
        if (at > size_ || n > size_ - at) damaged("structure past the end of the file");
        in_.seekg(static_cast<std::streamoff>(at));
        in_.read(reinterpret_cast<char*>(out), static_cast<std::streamsize>(n));
        if (!in_) damaged("read error");
    }

    [[nodiscard]] std::uint64_t offset(const std::uint32_t sector) const {
        return (std::uint64_t{sector} + 1) * sector_size_;
    }

    // the first count sectors of the chain starting at start
    [[nodiscard]] static std::vector<std::uint32_t> follow(const std::vector<std::uint32_t>& table, std::uint32_t start,
                                                           const std::uint64_t count) {
        std::vector<std::uint32_t> chain;
        while (chain.size() < count) {
            if (start >= table.size()) damaged(start == kEndOfChain ? "sector chain shorter than its stream" : "sector chain beyond its table");
            if (chain.size() >= table.size()) damaged("sector chain loops");
            chain.push_back(start);
            start = table[start];
        }
        return chain;
    }

    // the whole chain starting at start
    [[nodiscard]] static std::vector<std::uint32_t> follow_all(const std::vector<std::uint32_t>& table, std::uint32_t start) {
        std::vector<std::uint32_t> chain;
        while (start != kEndOfChain) {
            if (start >= table.size()) damaged("sector chain beyond its table");
            if (chain.size() >= table.size()) damaged("sector chain loops");
            chain.push_back(start);
            start = table[start];
        }
        return chain;
    }

    // reads size bytes from the sectors of chain, merging runs of consecutive sectors into one read
    void read_sectors(const std::vector<std::uint32_t>& chain, std::uint64_t size,
                      const std::function<void(std::span<const std::uint8_t>)>& sink) {
        std::vector<std::uint8_t> buffer;
        constexpr std::size_t kMaxRun = std::size_t{1} << 20;
        for (std::size_t i = 0; i < chain.size() && size > 0;) {
            std::size_t run = 1;
            while (i + run < chain.size() && chain[i + run] == chain[i] + run && run * sector_size_ < kMaxRun) ++run;
            const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(size, std::uint64_t{run} * sector_size_));
            buffer.resize(n);
            read_at(offset(chain[i]), buffer.data(), n);
            sink(buffer);
            size -= n;
            i += run;
        }
    }

    void read_fat() {
        const std::uint32_t count = read_le32(header_.data() + 44);
        if (count > sectors_) damaged("more FAT sectors than the file holds");
        std::vector<std::uint32_t> fat_sectors;
        for (std::size_t i = 0; i < kHeaderDifat && fat_sectors.size() < count; ++i) {
            fat_sectors.push_back(read_le32(header_.data() + 76 + 4 * i));
        }
        const std::size_t per_sector = sector_size_ / 4 - 1;
        std::vector<std::uint8_t> block(sector_size_);
        std::uint32_t sector = read_le32(header_.data() + 68);
        for (std::uint64_t steps = 0; fat_sectors.size() < count; ++steps) {
            if (steps >= sectors_) damaged("DIFAT chain loops");
            if (sector > kMaxRegSect) damaged("DIFAT shorter than the FAT");
            read_at(offset(sector), block.data(), block.size());
            for (std::size_t i = 0; i < per_sector && fat_sectors.size() < count; ++i) {
                fat_sectors.push_back(read_le32(block.data() + 4 * i));
            }
            sector = read_le32(block.data() + 4 * per_sector);
        }
        fat_.reserve(fat_sectors.size() * (sector_size_ / 4));
        for (const auto fat_sector : fat_sectors) {
            if (fat_sector > kMaxRegSect) damaged("FAT sector out of range");
            read_at(offset(fat_sector), block.data(), block.size());
            for (std::size_t i = 0; i < sector_size_ / 4; ++i) fat_.push_back(read_le32(block.data() + 4 * i));
        }
    }

    void read_elements() {
        std::vector<std::uint8_t> directory;
        for (const auto sector : follow_all(fat_, read_le32(header_.data() + 48))) {
            const auto at = directory.size();
            directory.resize(at + sector_size_);
            read_at(offset(sector), directory.data() + at, sector_size_);
        }
        const std::size_t count = directory.size() / kEntrySize;
        if (count == 0 || directory[66] != kRoot) damaged("no root entry");

        std::vector<bool> seen(count);
        // each storage's path, by index, so pending siblings share it
        std::vector<std::vector<std::u16string>> paths{{}};
        struct Pending {
            std::uint32_t node;
            std::size_t path;
        };
        std::vector<Pending> pending{{0, 0}};
        while (!pending.empty()) {
            const auto [node, path] = pending.back();
            pending.pop_back();
            if (node >= count) damaged("directory entry out of range");
            if (seen[node]) damaged("directory entry referenced twice");
            seen[node] = true;
            const std::uint8_t* raw = directory.data() + std::size_t{node} * kEntrySize;
            Element element;
            element.index = node;
            std::copy_n(raw, kEntrySize, element.raw.begin());
            element.type = raw[66];
            element.start = read_le32(raw + 116);
            // version 3 files may leave garbage in the size's high half
            element.size = major_ == 3 ? read_le32(raw + 120) : read_le64(raw + 120);
            if (node == 0) {
                if (const auto child = read_le32(raw + 76); child != kNoStream) pending.push_back({child, 0});
                elements_.push_back(std::move(element));
                continue;
            }
            if (element.type != kStorage && element.type != kStream) damaged("directory entry that is neither a stream nor a storage");
            for (const std::size_t link : {68u, 72u}) {
                if (const auto sibling = read_le32(raw + link); sibling != kNoStream) pending.push_back({sibling, path});
            }
            element.path = paths[path];
            element.path.push_back(entry_name(raw));
            if (element.type == kStorage) {
                element.size = 0;
                if (const auto child = read_le32(raw + 76); child != kNoStream) {
                    paths.push_back(element.path);
                    pending.push_back({child, paths.size() - 1});
                }
            }
            elements_.push_back(std::move(element));
        }
    }

    void load_mini_stream() {
        if (mini_loaded_) return;
        const std::uint32_t mini_fat_count = read_le32(header_.data() + 64);
        if (mini_fat_count > sectors_) damaged("more mini FAT sectors than the file holds");
        std::vector<std::uint8_t> block(sector_size_);
        for (const auto sector : follow(fat_, read_le32(header_.data() + 60), mini_fat_count)) {
            read_at(offset(sector), block.data(), block.size());
            for (std::size_t i = 0; i < sector_size_ / 4; ++i) mini_fat_.push_back(read_le32(block.data() + 4 * i));
        }
        const auto& root = elements_.front();
        if (root.size > size_) damaged("mini stream larger than the file");
        mini_stream_.reserve(static_cast<std::size_t>(root.size));
        read_sectors(follow(fat_, root.start, ceil_div(root.size, sector_size_)), root.size,
                     [&](const std::span<const std::uint8_t> piece) { mini_stream_.insert(mini_stream_.end(), piece.begin(), piece.end()); });
        mini_loaded_ = true;
    }

    std::ifstream in_;
    std::uint64_t size_ = 0;
    std::array<std::uint8_t, kHeaderSize> header_{};
    unsigned major_ = 3;
    std::size_t sector_size_ = 512;
    std::uint64_t sectors_ = 0;
    std::vector<std::uint32_t> fat_;
    std::vector<Element> elements_;
    bool mini_loaded_ = false;
    std::vector<std::uint32_t> mini_fat_;
    std::vector<std::uint8_t> mini_stream_;
};

void put32(std::vector<std::uint8_t>& bytes, const std::size_t at, const std::uint32_t value) {
    write_le(bytes.data() + at, value, 4);
}

void put64(std::vector<std::uint8_t>& bytes, const std::size_t at, const std::uint64_t value) {
    write_le(bytes.data() + at, value, 8);
}

// links count sectors from first into one chain of table
void link_chain(std::vector<std::uint32_t>& table, const std::uint64_t first, const std::uint64_t count) {
    for (std::uint64_t i = 0; i < count; ++i) {
        table[static_cast<std::size_t>(first + i)] = i + 1 < count ? static_cast<std::uint32_t>(first + i + 1) : kEndOfChain;
    }
}

void write_table(std::ofstream& out, const std::vector<std::uint32_t>& table) {
    std::vector<std::uint8_t> bytes(table.size() * 4);
    for (std::size_t i = 0; i < table.size(); ++i) put32(bytes, 4 * i, table[i]);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

void pad(std::ofstream& out, const std::uint64_t written, const std::uint64_t unit) {
    static constexpr std::array<char, 4096> kZeros{};
    auto left = ceil_div(written, unit) * unit - written;
    while (left > 0) {
        const auto n = std::min<std::uint64_t>(left, kZeros.size());
        out.write(kZeros.data(), static_cast<std::streamsize>(n));
        left -= n;
    }
}

}

std::vector<Entry> read_directory(const std::filesystem::path& file) {
    CompoundFile compound(file);
    std::vector<Entry> entries;
    for (const auto& element : compound.elements()) {
        if (element.index == 0) continue;
        entries.push_back({element.path, element.type == kStorage, element.size});
    }
    std::sort(entries.begin(), entries.end());
    return entries;
}

Streams read_streams(const std::filesystem::path& file,
                     const std::function<bool(const Entry&, std::span<const std::uint8_t>)>& wanted) {
    CompoundFile compound(file);
    Streams streams;
    for (const auto& element : compound.elements()) {
        if (element.index == 0 || element.type != kStream) continue;
        Element start = element;
        // a short one is in the mini stream, which its size tells
        if (element.size > kMiniCutoff) start.size = kMiniCutoff;
        const auto head = compound.stream(start);
        if (!wanted({element.path, false, element.size}, std::span(head).first(std::min<std::size_t>(head.size(), 64)))) continue;
        streams.emplace(element.path, compound.stream(element));
    }
    return streams;
}

static void write_compact(const std::filesystem::path& source, const std::filesystem::path& dest, const Streams& replaced) {
    CompoundFile in(source);
    auto elements = in.elements();
    for (auto& e : elements) {
        if (e.index == 0 || e.type != kStream) continue;
        if (const auto r = replaced.find(e.path); r != replaced.end()) e.size = r->second.size();
    }
    std::unordered_map<std::uint32_t, std::uint32_t> renumbered;
    for (std::size_t i = 0; i < elements.size(); ++i) renumbered[elements[i].index] = static_cast<std::uint32_t>(i);

    const bool large = std::any_of(elements.begin() + 1, elements.end(), [](const Element& e) { return e.size > kV3MaxStream; });
    const unsigned shift = large ? 12 : 9;
    const std::uint64_t sector_size = std::uint64_t{1} << shift;
    const std::uint64_t per_sector = sector_size / 4;

    // big streams first, each in consecutive sectors, then the mini stream, mini FAT, directory, FAT and DIFAT
    std::vector<std::uint32_t> start(elements.size(), 0);
    std::uint64_t sectors = 0;
    std::uint64_t mini_sectors = 0;
    for (std::size_t i = 1; i < elements.size(); ++i) {
        const auto& e = elements[i];
        if (e.type != kStream) continue;
        if (e.size == 0) {
            start[i] = kEndOfChain;
        } else if (e.size < kMiniCutoff) {
            start[i] = static_cast<std::uint32_t>(mini_sectors);
            mini_sectors += ceil_div(e.size, kMiniSectorSize);
        } else {
            start[i] = static_cast<std::uint32_t>(sectors);
            sectors += ceil_div(e.size, sector_size);
        }
    }
    const std::uint64_t mini_bytes = mini_sectors * kMiniSectorSize;
    const std::uint64_t mini_stream_start = sectors;
    sectors += ceil_div(mini_bytes, sector_size);
    const std::uint64_t mini_fat_start = sectors;
    const std::uint64_t mini_fat_sectors = ceil_div(mini_sectors * 4, sector_size);
    sectors += mini_fat_sectors;
    const std::uint64_t directory_start = sectors;
    const std::uint64_t directory_sectors = ceil_div(elements.size() * kEntrySize, sector_size);
    sectors += directory_sectors;
    // the FAT and DIFAT sectors count themselves
    std::uint64_t fat_sectors = 0;
    std::uint64_t difat_sectors = 0;
    for (;;) {
        const auto total = sectors + fat_sectors + difat_sectors;
        const auto fat_needed = ceil_div(total, per_sector);
        const auto difat_needed = fat_needed > kHeaderDifat ? ceil_div(fat_needed - kHeaderDifat, per_sector - 1) : 0;
        if (fat_needed == fat_sectors && difat_needed == difat_sectors) break;
        fat_sectors = fat_needed;
        difat_sectors = difat_needed;
    }
    const std::uint64_t fat_start = sectors;
    const std::uint64_t difat_start = fat_start + fat_sectors;
    if (difat_start + difat_sectors > kMaxRegSect) throw std::runtime_error("cfbf: too large to rewrite");

    std::vector<std::uint32_t> fat(static_cast<std::size_t>(fat_sectors * per_sector), kFreeSect);
    std::vector<std::uint32_t> mini_fat(static_cast<std::size_t>(mini_fat_sectors * per_sector), kFreeSect);
    for (std::size_t i = 1; i < elements.size(); ++i) {
        const auto& e = elements[i];
        if (e.type != kStream || e.size == 0) continue;
        if (e.size < kMiniCutoff) {
            link_chain(mini_fat, start[i], ceil_div(e.size, kMiniSectorSize));
        } else {
            link_chain(fat, start[i], ceil_div(e.size, sector_size));
        }
    }
    link_chain(fat, mini_stream_start, ceil_div(mini_bytes, sector_size));
    link_chain(fat, mini_fat_start, mini_fat_sectors);
    link_chain(fat, directory_start, directory_sectors);
    for (std::uint64_t i = 0; i < fat_sectors; ++i) fat[static_cast<std::size_t>(fat_start + i)] = kFatSect;
    for (std::uint64_t i = 0; i < difat_sectors; ++i) fat[static_cast<std::size_t>(difat_start + i)] = kDifSect;

    std::vector<std::uint8_t> directory(static_cast<std::size_t>(directory_sectors * sector_size), 0);
    for (std::size_t at = 0; at < directory.size(); at += kEntrySize) {
        put32(directory, at + 68, kNoStream);
        put32(directory, at + 72, kNoStream);
        put32(directory, at + 76, kNoStream);
    }
    const auto renumber = [&](const std::uint32_t link) { return link == kNoStream ? kNoStream : renumbered.at(link); };
    for (std::size_t i = 0; i < elements.size(); ++i) {
        const auto& e = elements[i];
        const std::size_t at = i * kEntrySize;
        std::copy(e.raw.begin(), e.raw.end(), directory.begin() + static_cast<std::ptrdiff_t>(at));
        const bool root = i == 0;
        put32(directory, at + 68, root ? kNoStream : renumber(read_le32(e.raw.data() + 68)));
        put32(directory, at + 72, root ? kNoStream : renumber(read_le32(e.raw.data() + 72)));
        put32(directory, at + 76, e.type == kStream ? kNoStream : renumber(read_le32(e.raw.data() + 76)));
        if (root) {
            put32(directory, at + 116, mini_bytes > 0 ? static_cast<std::uint32_t>(mini_stream_start) : kEndOfChain);
            put64(directory, at + 120, mini_bytes);
        } else if (e.type == kStream) {
            put32(directory, at + 116, start[i]);
            put64(directory, at + 120, e.size);
        } else {
            put32(directory, at + 116, 0);
            put64(directory, at + 120, 0);
        }
    }

    std::vector<std::uint8_t> header(static_cast<std::size_t>(sector_size), 0);
    std::copy_n(in.header().begin(), 26, header.begin());
    write_le(header.data() + 26, large ? 4u : 3u, 2);
    write_le(header.data() + 28, 0xFFFEu, 2);
    write_le(header.data() + 30, shift, 2);
    write_le(header.data() + 32, 6u, 2);
    put32(header, 40, large ? static_cast<std::uint32_t>(directory_sectors) : 0);
    put32(header, 44, static_cast<std::uint32_t>(fat_sectors));
    put32(header, 48, static_cast<std::uint32_t>(directory_start));
    put32(header, 56, static_cast<std::uint32_t>(kMiniCutoff));
    put32(header, 60, mini_fat_sectors > 0 ? static_cast<std::uint32_t>(mini_fat_start) : kEndOfChain);
    put32(header, 64, static_cast<std::uint32_t>(mini_fat_sectors));
    put32(header, 68, difat_sectors > 0 ? static_cast<std::uint32_t>(difat_start) : kEndOfChain);
    put32(header, 72, static_cast<std::uint32_t>(difat_sectors));
    for (std::size_t i = 0; i < kHeaderDifat; ++i) {
        put32(header, 76 + 4 * i, i < fat_sectors ? static_cast<std::uint32_t>(fat_start + i) : kFreeSect);
    }
    std::vector<std::uint32_t> difat(static_cast<std::size_t>(difat_sectors * per_sector), kFreeSect);
    for (std::uint64_t d = 0; d < difat_sectors; ++d) {
        for (std::uint64_t j = 0; j + 1 < per_sector; ++j) {
            const auto fat_index = kHeaderDifat + d * (per_sector - 1) + j;
            if (fat_index < fat_sectors) difat[static_cast<std::size_t>(d * per_sector + j)] = static_cast<std::uint32_t>(fat_start + fat_index);
        }
        difat[static_cast<std::size_t>(d * per_sector + per_sector - 1)] =
            d + 1 < difat_sectors ? static_cast<std::uint32_t>(difat_start + d + 1) : kEndOfChain;
    }

    {
        std::ofstream out(dest, std::ios::binary | std::ios::trunc);
        if (!out) throw std::runtime_error("cfbf: cannot create the output");
        out.write(reinterpret_cast<const char*>(header.data()), static_cast<std::streamsize>(header.size()));
        const auto copy = [&](const Element& e, const std::uint64_t unit) {
            std::uint64_t written = 0;
            const auto write = [&](const std::span<const std::uint8_t> piece) {
                out.write(reinterpret_cast<const char*>(piece.data()), static_cast<std::streamsize>(piece.size()));
                written += piece.size();
            };
            if (const auto r = replaced.find(e.path); r != replaced.end()) {
                write(r->second);
            } else {
                in.read_stream(e, write);
            }
            if (written != e.size) damaged("stream shorter than its size");
            pad(out, written, unit);
        };
        for (std::size_t i = 1; i < elements.size(); ++i) {
            if (elements[i].type == kStream && elements[i].size >= kMiniCutoff) copy(elements[i], sector_size);
        }
        for (std::size_t i = 1; i < elements.size(); ++i) {
            if (elements[i].type == kStream && elements[i].size > 0 && elements[i].size < kMiniCutoff) copy(elements[i], kMiniSectorSize);
        }
        pad(out, mini_bytes, sector_size);
        write_table(out, mini_fat);
        out.write(reinterpret_cast<const char*>(directory.data()), static_cast<std::streamsize>(directory.size()));
        write_table(out, fat);
        write_table(out, difat);
        out.close();
        if (!out) throw std::runtime_error("cfbf: cannot write the output");
    }
}

void rewrite(const std::filesystem::path& source, const std::filesystem::path& dest, const Streams& replaced) {
    try {
        write_compact(source, dest, replaced);
        if (!same_content(source, dest, replaced)) throw std::runtime_error("cfbf: the rewritten file reads back differently");
    } catch (...) {
        std::error_code ec;
        std::filesystem::remove(dest, ec);
        throw;
    }
}

bool same_content(const std::filesystem::path& a, const std::filesystem::path& b, const Streams& replaced) {
    try {
        CompoundFile left(a);
        CompoundFile right(b);
        if (left.elements().size() != right.elements().size()) return false;
        std::map<std::vector<std::u16string>, const Element*> by_path;
        for (const auto& e : right.elements()) {
            if (e.index != 0) by_path[e.path] = &e;
        }
        const auto same_metadata = [](const Element& x, const Element& y) {
            return std::equal(x.raw.begin() + kMetadataBegin, x.raw.begin() + kMetadataEnd, y.raw.begin() + kMetadataBegin);
        };
        if (!same_metadata(left.elements().front(), right.elements().front())) return false;
        for (const auto& e : left.elements()) {
            if (e.index == 0) continue;
            const auto found = by_path.find(e.path);
            if (found == by_path.end()) return false;
            const Element& other = *found->second;
            if (e.type != other.type || !same_metadata(e, other)) return false;
            if (const auto r = replaced.find(e.path); e.type == kStream && r != replaced.end()) {
                if (other.size != r->second.size() || right.stream(other) != r->second) return false;
                continue;
            }
            if (e.size != other.size) return false;
            if (e.type == kStream && left.stream(e) != right.stream(other)) return false;
        }
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

}
