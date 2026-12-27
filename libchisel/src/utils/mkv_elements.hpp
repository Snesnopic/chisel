//
// Created by Giuseppe Francione on 24/12/26.
//

/**
 * @file mkv_elements.hpp
 * @brief The EBML and Matroska reading that the track verifier and the writer share.
 */
#ifndef CHISEL_MKV_ELEMENTS_HPP
#define CHISEL_MKV_ELEMENTS_HPP

#include <libdeflate.h>
#include <zlib.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <utility>
#include <vector>

namespace chisel::mkv {

namespace fs = std::filesystem;

inline constexpr std::uint32_t kEbmlHeader = 0x1A45DFA3;
inline constexpr std::uint32_t kSegment = 0x18538067;
inline constexpr std::uint32_t kSeekHead = 0x114D9B74;
inline constexpr std::uint32_t kInfo = 0x1549A966;
inline constexpr std::uint32_t kTimestampScale = 0x2AD7B1;
inline constexpr std::uint64_t kUsualScale = 1000000;
inline constexpr std::uint32_t kTracks = 0x1654AE6B;
inline constexpr std::uint32_t kCluster = 0x1F43B675;
inline constexpr std::uint32_t kCues = 0x1C53BB6B;
inline constexpr std::uint32_t kAttachments = 0x1941A469;
inline constexpr std::uint32_t kChapters = 0x1043A770;
inline constexpr std::uint32_t kTags = 0x1254C367;
inline constexpr std::uint32_t kTrackEntry = 0xAE;
inline constexpr std::uint32_t kTrackNumber = 0xD7;
inline constexpr std::uint32_t kTrackUid = 0x73C5;
inline constexpr std::uint32_t kCodecId = 0x86;
inline constexpr std::uint32_t kCodecPrivate = 0x63A2;
inline constexpr std::uint32_t kContentEncodings = 0x6D80;
inline constexpr std::uint32_t kContentEncoding = 0x6240;
inline constexpr std::uint32_t kEncodingScope = 0x5032;
inline constexpr std::uint32_t kEncodingType = 0x5033;
inline constexpr std::uint32_t kCompression = 0x5034;
inline constexpr std::uint32_t kEncryption = 0x5035;
inline constexpr std::uint32_t kCompAlgo = 0x4254;
inline constexpr std::uint32_t kCompSettings = 0x4255;
inline constexpr std::uint32_t kSimpleBlock = 0xA3;
inline constexpr std::uint32_t kBlockGroup = 0xA0;
inline constexpr std::uint32_t kBlock = 0xA1;
inline constexpr std::uint32_t kEncryptedBlock = 0xAF;
inline constexpr std::uint32_t kBlockAdditions = 0x75A1;
inline constexpr std::uint32_t kBlockMore = 0xA6;
inline constexpr std::uint32_t kBlockAddId = 0xEE;
inline constexpr std::uint32_t kBlockAdditional = 0xA5;
inline constexpr std::uint32_t kDiscardPadding = 0x75A2;
inline constexpr std::uint32_t kSeek = 0x4DBB;
inline constexpr std::uint32_t kSeekId = 0x53AB;
inline constexpr std::uint32_t kSeekPosition = 0x53AC;
inline constexpr std::uint32_t kCuePoint = 0xBB;
inline constexpr std::uint32_t kCueTrackPositions = 0xB7;
inline constexpr std::uint32_t kCueTrack = 0xF7;
inline constexpr std::uint32_t kCueClusterPosition = 0xF1;
inline constexpr std::uint32_t kCueRelativePosition = 0xF0;
inline constexpr std::uint32_t kVoid = 0xEC;
inline constexpr std::uint32_t kCrc32 = 0xBF;
inline constexpr std::uint32_t kTimestamp = 0xE7;
inline constexpr std::uint32_t kPosition = 0xA7;
inline constexpr std::uint32_t kPrevSize = 0xAB;
inline constexpr std::uint32_t kBlockDuration = 0x9B;
inline constexpr std::uint32_t kReferenceBlock = 0xFB;
inline constexpr std::uint32_t kDocType = 0x4282;
inline constexpr std::uint32_t kAttachedFile = 0x61A7;
inline constexpr std::uint32_t kFileName = 0x466E;
inline constexpr std::uint32_t kFileMediaType = 0x4660;
inline constexpr std::uint32_t kFileData = 0x465C;
inline constexpr std::uint32_t kFileUid = 0x46AE;
inline constexpr std::uint64_t kUnknownSize = ~0ull;
inline constexpr std::uint64_t kMaxElement = 1ull << 30;  ///< largest element or frame held in memory at once

struct Digest {
    std::uint64_t bytes = 0;
    std::uint32_t crc = 0;
    std::uint32_t adler = 1;

    void add(const std::uint8_t* p, const std::size_t n) {
        // libdeflate takes a null buffer as a request for the initial value
        if (n == 0) return;
        crc = libdeflate_crc32(crc, p, n);
        adler = libdeflate_adler32(adler, p, n);
        bytes += n;
    }
    void add_number(const std::uint64_t v) {
        std::array<std::uint8_t, 8> b{};
        for (unsigned i = 0; i < 8; ++i) b[i] = static_cast<std::uint8_t>(v >> (8 * i));
        add(b.data(), b.size());
    }
    bool operator==(const Digest&) const = default;
};

inline bool is_level1(const std::uint32_t id) {
    switch (id) {
        case kSeekHead: case kInfo: case kTracks: case kCluster: case kCues:
        case kAttachments: case kChapters: case kTags:
            return true;
        default:
            return false;
    }
}

/**
 * @brief Reads an element id (marker bits kept) and data size from p[at..len), moving at past them.
 */
inline bool parse_header(const std::uint8_t* p, const std::size_t len, std::size_t& at, std::uint32_t& id, std::uint64_t& size) {
    if (at >= len || p[at] == 0) return false;
    unsigned n = 1;
    while (n <= 4 && !(p[at] & (0x80 >> (n - 1)))) ++n;
    if (n > 4 || at + n > len) return false;
    id = 0;
    for (unsigned i = 0; i < n; ++i) id = id << 8 | p[at + i];
    at += n;
    if (at >= len || p[at] == 0) return false;
    unsigned m = 1;
    while (m <= 8 && !(p[at] & (0x80 >> (m - 1)))) ++m;
    if (m > 8 || at + m > len) return false;
    std::uint64_t v = p[at] & (0xFF >> m);
    bool all_ones = v == (0xFFu >> m);
    for (unsigned i = 1; i < m; ++i) {
        v = v << 8 | p[at + i];
        all_ones = all_ones && p[at + i] == 0xFF;
    }
    at += m;
    size = all_ones ? kUnknownSize : v;
    return true;
}

inline std::uint64_t unsigned_value(const std::uint8_t* p, const std::uint64_t n) {
    std::uint64_t v = 0;
    for (std::uint64_t i = 0; i < n && i < 8; ++i) v = v << 8 | p[i];
    return v;
}

inline std::int64_t signed_value(const std::uint8_t* p, const std::uint64_t n) {
    if (n == 0 || n > 8) return 0;
    const std::uint64_t v = unsigned_value(p, n);
    const unsigned unused = 64 - 8 * static_cast<unsigned>(n);
    return unused == 0 ? static_cast<std::int64_t>(v) : static_cast<std::int64_t>(v << unused) >> unused;
}

/**
 * @brief Calls visit(id, data, size) for every child of the master element held in p[0..len).
 */
template <typename Visit>
bool for_children(const std::uint8_t* p, const std::size_t len, Visit visit) {
    std::size_t at = 0;
    while (at < len) {
        std::uint32_t id = 0;
        std::uint64_t size = 0;
        if (!parse_header(p, len, at, id, size) || size == kUnknownSize || size > len - at) return false;
        if (!visit(id, p + at, static_cast<std::size_t>(size))) return false;
        at += static_cast<std::size_t>(size);
    }
    return true;
}

inline std::optional<std::vector<std::uint8_t>> inflate_all(const std::uint8_t* p, const std::size_t n) {
    z_stream z{};
    if (inflateInit(&z) != Z_OK) return std::nullopt;
    std::vector<std::uint8_t> out(std::min<std::size_t>(n, kMaxElement / 4) * 4 + 64);
    z.next_in = const_cast<Bytef*>(p);
    z.avail_in = static_cast<uInt>(n);
    int r = Z_OK;
    while (r == Z_OK) {
        if (z.total_out == out.size()) {
            if (out.size() >= kMaxElement) break;
            out.resize(out.size() * 2);
        }
        z.next_out = out.data() + z.total_out;
        z.avail_out = static_cast<uInt>(out.size() - z.total_out);
        r = inflate(&z, Z_NO_FLUSH);
        if (r == Z_BUF_ERROR && z.avail_out == 0) r = Z_OK;
    }
    const auto total = z.total_out;
    inflateEnd(&z);
    if (r != Z_STREAM_END) return std::nullopt;
    out.resize(total);
    return out;
}

inline bool read_vint(const std::uint8_t* p, const std::size_t len, std::size_t& at, std::uint64_t& value, unsigned& length) {
    if (at >= len || p[at] == 0) return false;
    length = 1;
    while (length <= 8 && !(p[at] & (0x80 >> (length - 1)))) ++length;
    if (length > 8 || at + length > len) return false;
    value = p[at] & (0xFF >> length);
    for (unsigned i = 1; i < length; ++i) value = value << 8 | p[at + i];
    at += length;
    return true;
}

/**
 * @brief A Block or SimpleBlock taken apart: its header and where its frames are.
 */
struct BlockView {
    std::uint64_t track = 0;
    std::int16_t timestamp = 0;  ///< relative to the cluster's
    std::uint8_t flags = 0;
    std::vector<std::pair<const std::uint8_t*, std::size_t>> frames;
};

inline bool split_block(const std::uint8_t* p, const std::size_t len, BlockView& block) {
    std::size_t at = 0;
    unsigned vlen = 0;
    if (!read_vint(p, len, at, block.track, vlen) || at + 3 > len) return false;
    block.timestamp = static_cast<std::int16_t>(p[at] << 8 | p[at + 1]);
    block.flags = p[at + 2];
    block.frames.clear();
    at += 3;
    std::vector<std::size_t> sizes;
    const unsigned lacing = (block.flags >> 1) & 3;
    if (lacing == 0) {
        sizes.push_back(len - at);
    } else {
        if (at >= len) return false;
        const std::size_t count = p[at++] + 1u;
        std::size_t used = 0;
        if (lacing == 1) {
            for (std::size_t i = 0; i + 1 < count; ++i) {
                std::size_t s = 0;
                while (true) {
                    if (at >= len) return false;
                    const std::uint8_t b = p[at++];
                    s += b;
                    if (b != 0xFF) break;
                }
                sizes.push_back(s);
                used += s;
                if (used > len) return false;
            }
        } else if (lacing == 3) {
            std::uint64_t first = 0;
            if (!read_vint(p, len, at, first, vlen) || first > len) return false;
            sizes.push_back(static_cast<std::size_t>(first));
            used = static_cast<std::size_t>(first);
            std::int64_t previous = static_cast<std::int64_t>(first);
            for (std::size_t i = 1; i + 1 < count; ++i) {
                std::uint64_t raw = 0;
                if (!read_vint(p, len, at, raw, vlen)) return false;
                const std::int64_t delta = static_cast<std::int64_t>(raw) - ((std::int64_t{1} << (7 * vlen - 1)) - 1);
                previous += delta;
                if (previous < 0 || static_cast<std::uint64_t>(previous) > len) return false;
                sizes.push_back(static_cast<std::size_t>(previous));
                used += static_cast<std::size_t>(previous);
                if (used > len) return false;
            }
        } else {
            if ((len - at) % count != 0) return false;
            sizes.assign(count - 1, (len - at) / count);
            used = (len - at) / count * (count - 1);
        }
        if (used > len - at) return false;
        sizes.push_back(len - at - used);
    }

    for (const std::size_t size : sizes) {
        if (size > len - at) return false;
        block.frames.emplace_back(p + at, size);
        at += size;
    }
    return true;
}

/**
 * @brief Reads element headers and data straight from the file, for the levels too big to hold at once.
 */
class FileReader {
public:
    explicit FileReader(const fs::path& path) : in_(path, std::ios::binary) {
        std::error_code ec;
        size_ = fs::file_size(path, ec);
        if (ec) in_.setstate(std::ios::failbit);
    }
    [[nodiscard]] bool ok() const { return static_cast<bool>(in_); }
    [[nodiscard]] std::uint64_t size() const { return size_; }

    bool header(const std::uint64_t at, std::uint32_t& id, std::uint64_t& size, std::uint64_t& header_size) {
        std::array<std::uint8_t, 12> b{};
        const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(b.size(), size_ - std::min(size_, at)));
        if (n == 0 || !read(at, b.data(), n)) return false;
        std::size_t pos = 0;
        if (!parse_header(b.data(), n, pos, id, size)) return false;
        header_size = pos;
        return true;
    }

    bool read(const std::uint64_t at, std::uint8_t* out, const std::size_t n) {
        in_.clear();
        in_.seekg(static_cast<std::streamoff>(at));
        in_.read(reinterpret_cast<char*>(out), static_cast<std::streamsize>(n));
        return static_cast<std::size_t>(in_.gcount()) == n;
    }

private:
    std::ifstream in_;
    std::uint64_t size_ = 0;
};

} // namespace chisel::mkv

#endif // CHISEL_MKV_ELEMENTS_HPP
