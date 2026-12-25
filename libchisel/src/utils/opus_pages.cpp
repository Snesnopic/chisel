//
// Created by Giuseppe Francione on 25/12/26.
//

#include "opus_pages.hpp"
#include <algorithm>
#include <cstring>
#include <ogg/ogg.h>
#include <string_view>
#include <utility>

namespace chisel::opus {

namespace {

constexpr size_t kPageHeader = 27;
constexpr size_t kMaxSegments = 255;
constexpr uint8_t kContinued = 1, kFirst = 2, kLast = 4;

uint64_t little_endian(const uint8_t* p, const size_t n) {
    uint64_t v = 0;
    for (size_t i = n; i-- > 0;) v = v << 8 | p[i];
    return v;
}

bool starts_with(const std::vector<uint8_t>& packet, const std::string_view text) {
    return packet.size() >= text.size() && std::memcmp(packet.data(), text.data(), text.size()) == 0;
}

// what follows the comments may be dropped when it's only zeros
size_t used_part(const std::vector<uint8_t>& tags) {
    size_t at = 8;
    auto skip = [&] {
        if (tags.size() - at < 4) return false;
        const size_t n = little_endian(&tags[at], 4);
        at += 4;
        if (tags.size() - at < n) return false;
        at += n;
        return true;
    };
    if (!skip() || tags.size() - at < 4) return tags.size();
    const size_t count = little_endian(&tags[at], 4);
    at += 4;
    for (size_t i = 0; i < count; ++i) {
        if (!skip()) return tags.size();
    }
    const bool zeros = std::all_of(tags.begin() + static_cast<std::ptrdiff_t>(at), tags.end(), [](const uint8_t b) { return b == 0; });
    return zeros ? at : tags.size();
}

class Writer {
public:
    explicit Writer(const uint32_t serial) : serial_(serial) {}

    [[nodiscard]] bool empty() const { return lacing_.empty(); }
    [[nodiscard]] bool fits(const size_t packet) const { return lacing_.size() + packet / 255 + 1 <= kMaxSegments; }

    // a packet that needs more than a page goes on in the next one
    void add(const std::span<const uint8_t> packet) {
        size_t at = 0;
        for (size_t left = packet.size() / 255 + 1; left > 0; --left) {
            if (lacing_.size() == kMaxSegments) {
                flush(-1);
                flags_ = kContinued;
            }
            const size_t n = std::min<size_t>(packet.size() - at, 255);
            lacing_.push_back(static_cast<uint8_t>(n));
            body_.insert(body_.end(), packet.begin() + static_cast<std::ptrdiff_t>(at), packet.begin() + static_cast<std::ptrdiff_t>(at + n));
            at += n;
        }
    }

    void flush(const int64_t position, const bool last = false) {
        std::vector<uint8_t> header(kPageHeader, 0);
        std::memcpy(header.data(), "OggS", 4);
        header[5] = static_cast<uint8_t>(flags_ | (number_ == 0 ? kFirst : 0) | (last ? kLast : 0));
        for (unsigned i = 0; i < 8; ++i) header[6 + i] = static_cast<uint8_t>(static_cast<uint64_t>(position) >> 8 * i);
        for (unsigned i = 0; i < 4; ++i) header[14 + i] = static_cast<uint8_t>(serial_ >> 8 * i);
        for (unsigned i = 0; i < 4; ++i) header[18 + i] = static_cast<uint8_t>(number_ >> 8 * i);
        header[26] = static_cast<uint8_t>(lacing_.size());
        header.insert(header.end(), lacing_.begin(), lacing_.end());
        ogg_page page{.header = header.data(), .header_len = static_cast<long>(header.size()), .body = body_.data(), .body_len = static_cast<long>(body_.size())};
        ogg_page_checksum_set(&page);
        out_.insert(out_.end(), header.begin(), header.end());
        out_.insert(out_.end(), body_.begin(), body_.end());
        lacing_.clear();
        body_.clear();
        flags_ = 0;
        ++number_;
    }

    std::vector<uint8_t> take() { return std::move(out_); }

private:
    std::vector<uint8_t> out_, lacing_, body_;
    uint32_t serial_ = 0, number_ = 0;
    uint8_t flags_ = 0;
};

} // namespace

std::optional<uint32_t> duration(const std::span<const uint8_t> packet) {
    if (packet.empty()) return std::nullopt;
    const unsigned config = packet[0] >> 3, code = packet[0] & 3;
    uint32_t frame;
    if (config < 12) frame = (config & 3) == 3 ? 2880 : 480u << (config & 3);
    else if (config < 16) frame = 480u << (config & 1);
    else frame = 120u << (config & 3);
    if (code == 3 && packet.size() < 2) return std::nullopt;
    const uint32_t frames = code == 0 ? 1 : code < 3 ? 2 : packet[1] & 63;
    const uint32_t samples = frame * frames;
    if (samples == 0 || samples > 5760) return std::nullopt;
    return samples;
}

std::optional<Stream> read(const std::span<const uint8_t> file, std::string* damage) {
    auto broken = [&](const char* what) {
        if (damage) *damage = what;
        return std::nullopt;
    };
    Stream s;
    std::vector<uint8_t> partial, page;
    std::optional<int64_t> clock;
    uint32_t number = 0;
    size_t packets = 0;
    for (size_t at = 0; at < file.size(); ++number) {
        // nothing may follow the last page
        if (s.closed || file.size() - at < kPageHeader || std::memcmp(&file[at], "OggS", 4) != 0 || file[at + 4] != 0) return std::nullopt;
        const size_t segments = file[at + 26];
        if (file.size() - at < kPageHeader + segments) return std::nullopt;
        size_t size = kPageHeader + segments;
        for (size_t i = 0; i < segments; ++i) size += file[at + kPageHeader + i];
        if (file.size() - at < size) return std::nullopt;

        page.assign(file.begin() + static_cast<std::ptrdiff_t>(at), file.begin() + static_cast<std::ptrdiff_t>(at + size));
        ogg_page og{.header = page.data(), .header_len = static_cast<long>(kPageHeader + segments), .body = page.data() + kPageHeader + segments,
                    .body_len = static_cast<long>(size - kPageHeader - segments)};
        ogg_page_checksum_set(&og);
        if (std::memcmp(&page[22], &file[at + 22], 4) != 0) return broken("wrong page checksum");
        const uint8_t flags = page[5];
        const auto serial = static_cast<uint32_t>(little_endian(&page[14], 4));
        if (number == 0) s.serial = serial;
        // another stream, next to this one or after it
        if (serial != s.serial || ((flags & kFirst) != 0) != (number == 0)) return std::nullopt;
        if (little_endian(&page[18], 4) != number) return broken("missing pages");
        if (((flags & kContinued) != 0) != !partial.empty()) return std::nullopt;
        s.closed = (flags & kLast) != 0;
        const auto position = static_cast<int64_t>(little_endian(&page[6], 8));

        int64_t samples = 0;
        size_t completed = 0;
        const size_t before = packets;
        const uint8_t* p = og.body;
        for (size_t i = 0; i < segments; ++i) {
            const uint8_t n = page[kPageHeader + i];
            partial.insert(partial.end(), p, p + n);
            p += n;
            // a packet that ends with a full segment is followed by an empty one
            if (n == 255) continue;
            ++completed;
            std::vector<uint8_t> packet = std::exchange(partial, {});
            if (packets++ == 0) {
                s.head = std::move(packet);
            } else if (packets == 2) {
                s.tags = std::move(packet);
            } else {
                const auto d = duration(packet);
                if (!d) return std::nullopt;
                samples += *d;
                s.audio.push_back(std::move(packet));
            }
        }
        at += size;
        // the header has a page of its own, and the audio starts on a new one
        if (number == 0 && (packets != 1 || !partial.empty())) return std::nullopt;
        if (before < 2) {
            if (packets > 2 || (packets == 2 && !partial.empty())) return std::nullopt;
            continue;
        }
        if (completed == 0) {
            // a page without the end of a packet has no position, unless it closes the stream
            if (position == -1) continue;
            if (!s.closed || !clock || position < 0 || position > *clock) return std::nullopt;
            s.end = position;
            continue;
        }
        if (position < 0) return std::nullopt;
        if (!clock) {
            // a first page that is also the last one may stop early, so it can't start late
            s.start = s.closed ? 0 : position - samples;
            if (s.start < 0) return std::nullopt;
            clock = s.start;
        }
        *clock += samples;
        if (s.closed ? position > *clock : position != *clock) return std::nullopt;
        s.end = position;
    }
    if (!partial.empty() || s.audio.empty() || !starts_with(s.head, "OpusHead") || !starts_with(s.tags, "OpusTags")) return std::nullopt;
    return s;
}

std::optional<std::vector<uint8_t>> write(const Stream& stream) {
    Writer out(stream.serial);
    out.add(stream.head);
    out.flush(0);
    out.add(std::span<const uint8_t>(stream.tags).first(used_part(stream.tags)));
    out.flush(0);
    int64_t clock = stream.start;
    size_t pages = 0;
    for (const auto& packet : stream.audio) {
        if (!out.empty() && !out.fits(packet.size())) {
            // playback already stopped before this page's end
            if (clock > stream.end) return std::nullopt;
            out.flush(clock);
            ++pages;
        }
        out.add(packet);
        clock += *duration(packet);
    }
    if (pages == 0 && stream.closed && stream.start != 0) return std::nullopt;
    out.flush(stream.end, stream.closed);
    return out.take();
}

} // namespace chisel::opus
