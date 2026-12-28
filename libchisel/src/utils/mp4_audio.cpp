//
// Created by Giuseppe Francione on 24/12/26.
//

#include "mp4_audio.hpp"
#include "audio_frames.hpp"
#include "mkv_audio.hpp"
#include "mp4_boxes.hpp"
#include "../../include/file_utils.hpp"
#include "../../include/logger.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <vector>

/**
 * @file mp4_audio.cpp
 * @brief Reads the sample tables, has the frames compressed again, writes the file with the new sizes and offsets.
 */

namespace chisel {

namespace fs = std::filesystem;

namespace {

using Bytes = std::vector<std::uint8_t>;

constexpr std::uint64_t kMostMoov = 1ull << 30;
constexpr std::size_t kSampleSizeHeader = 20;  ///< of a stsz box, before its table

/// @brief A box inside the moov, by its place there.
struct Node {
    std::string type;
    std::size_t start = 0;
    std::size_t header = 8;
    std::size_t size = 0;

    [[nodiscard]] std::size_t payload() const { return start + header; }
    [[nodiscard]] std::size_t end() const { return start + size; }
};

// their tables can't be followed: the file stays as it is
struct Unsupported {};

void require(const bool ok) {
    if (!ok) throw Unsupported{};
}

bool is_container(const std::string& type) {
    return type == "moov" || type == "trak" || type == "mdia" || type == "minf" || type == "stbl";
}

// up to seven bytes that aren't a box may follow the last one
std::vector<Node> children(const Bytes& data, const std::size_t from, const std::size_t to) {
    std::vector<Node> nodes;
    for (std::size_t at = from; at + 8 <= to;) {
        Node n{.type = std::string(reinterpret_cast<const char*>(&data[at + 4]), 4), .start = at, .size = read_be32(&data[at])};
        require(n.size >= 8 && n.size <= to - at);
        nodes.push_back(std::move(n));
        at += nodes.back().size;
    }
    return nodes;
}

struct Mp4Track {
    std::string codec;    ///< as Matroska names it, empty for the tracks that stay as they are
    Bytes codec_private;
    std::size_t streaminfo = 0;   ///< where a FLAC track's begins
    std::optional<Node> sizes_box;
    std::optional<Node> chunks_box;
    std::optional<Node> offsets_box;
    std::uint32_t fixed_size = 0;
    std::uint32_t count = 0;
    std::size_t size_table = 0;
    std::uint32_t chunk_count = 0;
    std::size_t offset_table = 0;
    bool wide = false;
    std::vector<std::uint32_t> chunk_samples;

    // of a track to compress
    std::vector<std::uint64_t> starts;
    std::vector<std::uint32_t> sizes;
};

struct Movie {
    std::uint64_t file_size = 0;
    std::vector<mp4::Box> top;
    std::size_t moov = 0;  ///< in top
    Bytes data;            ///< the moov box
    std::vector<Mp4Track> tracks;

    [[nodiscard]] std::uint32_t sample_size(const Mp4Track& t, const std::uint32_t i) const {
        return t.fixed_size != 0 ? t.fixed_size : read_be32(&data[t.size_table + std::size_t{i} * 4]);
    }
    [[nodiscard]] std::uint64_t chunk_offset(const Mp4Track& t, const std::uint32_t i) const {
        return t.wide ? read_be64(&data[t.offset_table + std::size_t{i} * 8]) : read_be32(&data[t.offset_table + std::size_t{i} * 4]);
    }
};

// the length of an MPEG-4 descriptor, seven bits in each byte
std::size_t descriptor(const Bytes& d, std::size_t& at, const std::size_t end, const std::uint8_t tag) {
    require(at < end && d[at] == tag);
    ++at;
    std::size_t length = 0;
    for (int i = 0; i < 4; ++i) {
        require(at < end);
        length = length << 7 | (d[at] & 0x7f);
        if ((d[at++] & 0x80) == 0) break;
    }
    return length;
}

bool is_mp3_esds(const Bytes& d, const Node& esds) {
    std::size_t at = esds.payload() + 4;
    descriptor(d, at, esds.end(), 3);
    require(at + 3 <= esds.end());
    const std::uint8_t flags = d[at + 2];
    at += 3;
    if ((flags & 0x80) != 0) at += 2;
    if ((flags & 0x40) != 0) {
        require(at < esds.end());
        at += 1u + d[at];
    }
    if ((flags & 0x20) != 0) at += 2;
    descriptor(d, at, esds.end(), 4);
    require(at < esds.end());
    return d[at] == 0x69 || d[at] == 0x6b;
}

void read_description(const Bytes& d, const Node& stsd, Mp4Track& t) {
    if (stsd.size < 8 + 8 + 36 || read_be32(&d[stsd.payload() + 4]) != 1) return;
    const std::size_t entry = stsd.payload() + 8;
    const std::size_t size = read_be32(&d[entry]);
    require(size <= stsd.end() - entry);
    const std::string type(reinterpret_cast<const char*>(&d[entry + 4]), 4);
    const bool quicktime = type == ".mp3" || type == std::string("ms\0U", 4);
    if (type != "mp4a" && type != "fLaC" && !quicktime) return;
    // QuickTime's second version adds four numbers, and says whether packets vary in size
    const unsigned version = read_be16(&d[entry + 16]);
    if (version > 1 || size < 36 || (version == 1 && (size < 52 || read_be16(&d[entry + 28]) != 0xfffe))) return;
    if (quicktime) {
        t.codec = "A_MPEG/L3";
        return;
    }
    std::vector<Node> boxes = children(d, entry + (version == 1 ? 52 : 36), entry + size);
    for (std::size_t i = 0; i < boxes.size(); ++i) {
        const Node box = boxes[i];
        if (box.type == "wave") {
            const auto inside = children(d, box.payload(), box.end());
            boxes.insert(boxes.end(), inside.begin(), inside.end());
        } else if (box.type == "esds" && type == "mp4a" && box.size > 12 && is_mp3_esds(d, box)) {
            t.codec = "A_MPEG/L3";
        } else if (box.type == "dfLa" && type == "fLaC" && box.size >= 12 + 38) {
            t.codec = "A_FLAC";
            t.streaminfo = box.payload() + 4;
            t.codec_private = {'f', 'L', 'a', 'C'};
            t.codec_private.insert(t.codec_private.end(), d.begin() + static_cast<std::ptrdiff_t>(t.streaminfo), d.begin() + static_cast<std::ptrdiff_t>(box.end()));
        }
    }
}

Mp4Track read_track(const Bytes& d, const Node& trak, const std::uint64_t file_size) {
    Mp4Track t;
    std::optional<Node> description;
    std::vector<Node> pending = children(d, trak.payload(), trak.end());
    for (std::size_t i = 0; i < pending.size(); ++i) {
        const Node box = pending[i];
        if (is_container(box.type)) {
            const auto inside = children(d, box.payload(), box.end());
            pending.insert(pending.end(), inside.begin(), inside.end());
            continue;
        }
        std::optional<Node>* const slot = box.type == "stsd" ? &description : box.type == "stsz" || box.type == "stz2" ? &t.sizes_box :
                                          box.type == "stsc" ? &t.chunks_box : box.type == "stco" || box.type == "co64" ? &t.offsets_box : nullptr;
        if (slot == nullptr) continue;
        require(!*slot);
        *slot = box;
    }
    require(description && t.sizes_box && t.chunks_box && t.offsets_box);
    require(t.sizes_box->type == "stsz" && t.sizes_box->size >= kSampleSizeHeader && t.chunks_box->size >= 16 && t.offsets_box->size >= 16);

    t.fixed_size = read_be32(&d[t.sizes_box->payload() + 4]);
    t.count = read_be32(&d[t.sizes_box->payload() + 8]);
    t.size_table = t.sizes_box->start + kSampleSizeHeader;
    require(t.fixed_size != 0 || t.count <= (t.sizes_box->size - kSampleSizeHeader) / 4);
    t.wide = t.offsets_box->type == "co64";
    t.chunk_count = read_be32(&d[t.offsets_box->payload() + 4]);
    t.offset_table = t.offsets_box->payload() + 8;
    require(t.chunk_count <= (t.offsets_box->size - 16) / (t.wide ? 8 : 4));

    const std::uint32_t runs = read_be32(&d[t.chunks_box->payload() + 4]);
    require(runs <= (t.chunks_box->size - 16) / 12);
    t.chunk_samples.resize(t.chunk_count);
    std::uint64_t samples = 0;
    bool described = true;
    for (std::uint32_t r = 0; r < runs; ++r) {
        const std::uint8_t* const run = &d[t.chunks_box->payload() + 8 + std::size_t{r} * 12];
        const std::uint32_t first = read_be32(run);
        const std::uint64_t next = r + 1 < runs ? read_be32(run + 12) : std::uint64_t{t.chunk_count} + 1;
        require(first >= 1 && first < next && next <= std::uint64_t{t.chunk_count} + 1 && (r > 0 || first == 1));
        for (std::uint64_t c = first; c < next; ++c) t.chunk_samples[static_cast<std::size_t>(c - 1)] = read_be32(run + 4);
        samples += (next - first) * read_be32(run + 4);
        described = described && read_be32(run + 8) == 1;
    }
    require(samples == t.count);

    read_description(d, *description, t);
    // players skip samples without a description, and old QuickTime files count samples of sound instead of packets
    if (!described || t.count == 0 || (t.fixed_size != 0 && (t.fixed_size < 24 || t.fixed_size > file_size / t.count))) t.codec.clear();
    return t;
}

/// @brief The sample tables of a file with a track to compress, or nothing.
std::optional<Movie> read_movie(std::ifstream& in) {
    Movie m;
    in.seekg(0, std::ios::end);
    m.file_size = static_cast<std::uint64_t>(in.tellg());
    m.top = mp4::parse_boxes(in, 0, m.file_size);
    std::optional<std::size_t> moov;
    for (std::size_t i = 0; i < m.top.size(); ++i) {
        if (m.top[i].fourcc == "moof") return std::nullopt;
        if (m.top[i].fourcc != "moov") continue;
        if (moov) return std::nullopt;
        moov = i;
    }
    if (!moov || m.top[*moov].header_size != 8 || !m.top[*moov].explicit_size || m.top[*moov].total_size > kMostMoov) return std::nullopt;
    m.moov = *moov;
    m.data.resize(static_cast<std::size_t>(m.top[*moov].total_size));
    in.seekg(static_cast<std::streamoff>(m.top[*moov].start));
    if (!in.read(reinterpret_cast<char*>(m.data.data()), static_cast<std::streamsize>(m.data.size()))) throw std::runtime_error("mp4: read failed");
    // most files have neither: their tables needn't be looked at
    const auto mentions = [&](const std::string_view type) { return std::ranges::search(m.data, type, [](const std::uint8_t a, const char b) { return a == static_cast<std::uint8_t>(b); }).begin() != m.data.end(); };
    if (!mentions("mp4a") && !mentions("fLaC") && !mentions(".mp3") && !mentions(std::string_view("ms\0U", 4))) return std::nullopt;

    for (const Node& box : children(m.data, 8, m.data.size())) {
        if (box.type == "mvex") return std::nullopt;
        if (box.type == "trak") m.tracks.push_back(read_track(m.data, box, m.file_size));
    }
    if (std::ranges::all_of(m.tracks, [](const Mp4Track& t) { return t.codec.empty(); })) return std::nullopt;

    // where every sample of those tracks is, and that nothing else is there
    std::vector<std::pair<std::uint64_t, std::uint64_t>> used;
    for (Mp4Track& t : m.tracks) {
        std::uint32_t sample = 0;
        for (std::uint32_t c = 0; c < t.chunk_count; ++c) {
            const std::uint64_t start = m.chunk_offset(t, c);
            std::uint64_t at = start;
            if (t.codec.empty() && t.fixed_size != 0) {
                at += std::uint64_t{t.fixed_size} * t.chunk_samples[c];
            } else {
                for (std::uint32_t i = 0; i < t.chunk_samples[c]; ++i, ++sample) {
                    const std::uint32_t size = m.sample_size(t, sample);
                    if (!t.codec.empty()) {
                        require(size > 0);
                        t.starts.push_back(at);
                        t.sizes.push_back(size);
                    }
                    at += size;
                }
            }
            require(at >= start && at <= m.file_size);
            used.emplace_back(start, at);
        }
    }
    std::ranges::sort(used);
    for (std::size_t i = 1; i < used.size(); ++i) require(used[i].first >= used[i - 1].second && used[i].first != used[i - 1].first);
    return m;
}

/// @brief A sample whose size changes, in the order of the file.
struct Moved {
    std::uint64_t start = 0;
    std::uint32_t size = 0;
    std::uint32_t fresh = 0;
    std::uint32_t track = 0;
    std::uint64_t source = 0;  ///< in the track's new frames
};

/// @brief The moov box with new sample sizes and offsets.
class MoovWriter {
public:
    MoovWriter(const Movie& movie, const std::map<std::size_t, const MkvTrackFrames*>& fresh, const std::vector<Moved>& moved) : m_(movie), moved_(moved) {
        for (std::size_t i = 0; i < m_.tracks.size(); ++i) {
            const Mp4Track& t = m_.tracks[i];
            offsets_[t.offsets_box->start] = &t;
            const auto it = fresh.find(i);
            if (it == fresh.end()) continue;
            sizes_[t.sizes_box->start] = &it->second->sizes;
            growth_ += static_cast<std::int64_t>(kSampleSizeHeader + it->second->sizes.size() * 4) - static_cast<std::int64_t>(t.sizes_box->size);
            if (t.streaminfo != 0) headers_.emplace_back(t.streaminfo, &it->second->codec_private);
        }
        shifts_.reserve(moved.size() + 1);
        std::int64_t shift = 0;
        shifts_.push_back(0);
        for (const Moved& s : moved) shifts_.push_back(shift += static_cast<std::int64_t>(s.fresh) - static_cast<std::int64_t>(s.size));
    }

    /// @brief How many bytes a stretch of the file gains.
    [[nodiscard]] std::int64_t shift(const std::uint64_t from, const std::uint64_t to) const { return shifts_[before(to)] - shifts_[before(from)]; }

    [[nodiscard]] Bytes write() {
        out_.reserve(static_cast<std::size_t>(static_cast<std::int64_t>(m_.data.size()) + growth_));
        put({.type = "moov", .start = 0, .size = m_.data.size()});
        return std::move(out_);
    }

private:
    [[nodiscard]] std::size_t before(const std::uint64_t position) const {
        return static_cast<std::size_t>(std::ranges::lower_bound(moved_, position, {}, &Moved::start) - moved_.begin());
    }

    [[nodiscard]] std::uint64_t moved_to(const std::uint64_t position) const {
        const std::int64_t by = shifts_[before(position)] + (position > m_.top[m_.moov].start ? growth_ : 0);
        return static_cast<std::uint64_t>(static_cast<std::int64_t>(position) + by);
    }

    void copy(const std::size_t from, const std::size_t to) {
        out_.insert(out_.end(), m_.data.begin() + static_cast<std::ptrdiff_t>(from), m_.data.begin() + static_cast<std::ptrdiff_t>(to));
    }

    void put(const Node& box) {
        const std::size_t start = out_.size();
        if (is_container(box.type)) {
            copy(box.start, box.payload());
            std::size_t at = box.payload();
            for (const Node& child : children(m_.data, box.payload(), box.end())) {
                put(child);
                at = child.end();
            }
            copy(at, box.end());
            write_be32(&out_[start], static_cast<std::uint32_t>(out_.size() - start));
            return;
        }
        if (const auto it = sizes_.find(box.start); it != sizes_.end()) {
            const std::vector<std::uint32_t>& sizes = *it->second;
            copy(box.start, box.start + kSampleSizeHeader);
            out_.resize(start + kSampleSizeHeader + sizes.size() * 4);
            write_be32(&out_[start], static_cast<std::uint32_t>(out_.size() - start));
            write_be32(&out_[start + 12], 0);
            for (std::size_t i = 0; i < sizes.size(); ++i) write_be32(&out_[start + kSampleSizeHeader + i * 4], sizes[i]);
            return;
        }
        copy(box.start, box.end());
        if (const auto it = offsets_.find(box.start); it != offsets_.end()) {
            const Mp4Track& t = *it->second;
            std::uint8_t* const table = &out_[start + t.offset_table - box.start];
            for (std::uint32_t i = 0; i < t.chunk_count; ++i) {
                const std::uint64_t to = moved_to(m_.chunk_offset(t, i));
                require(t.wide || to <= std::numeric_limits<std::uint32_t>::max());
                if (t.wide) write_be64(table + std::size_t{i} * 8, to);
                else write_be32(table + std::size_t{i} * 4, static_cast<std::uint32_t>(to));
            }
        }
        for (const auto& [at, header] : headers_) {
            // Matroska's copy begins with "fLaC"
            if (at >= box.start && at < box.end()) std::copy(header->begin() + 4, header->end(), out_.begin() + static_cast<std::ptrdiff_t>(start + at - box.start));
        }
    }

    const Movie& m_;
    const std::vector<Moved>& moved_;
    std::vector<std::int64_t> shifts_;
    std::map<std::size_t, const std::vector<std::uint32_t>*> sizes_;
    std::map<std::size_t, const Mp4Track*> offsets_;
    std::vector<std::pair<std::size_t, const Bytes*>> headers_;
    std::int64_t growth_ = 0;
    Bytes out_;
};

class FileReader {
public:
    explicit FileReader(const fs::path& path) : in_(path, std::ios::binary) {}

    const std::uint8_t* read(const std::uint64_t at, const std::size_t size) {
        if (buffer_.size() < size) buffer_.resize(size);
        if (at != at_) in_.seekg(static_cast<std::streamoff>(at));
        if (!in_.read(reinterpret_cast<char*>(buffer_.data()), static_cast<std::streamsize>(size))) throw std::runtime_error("mp4: read failed");
        at_ = at + size;
        return buffer_.data();
    }

    void copy(std::ofstream& out, std::uint64_t from, const std::uint64_t to) {
        while (from < to) {
            const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(1 << 20, to - from));
            out.write(reinterpret_cast<const char*>(read(from, n)), static_cast<std::streamsize>(n));
            from += n;
        }
    }

private:
    std::ifstream in_;
    Bytes buffer_;
    std::uint64_t at_ = 0;
};

/// @brief Copies a file with its new moov box and samples in place of the old ones.
void write_movie(const Movie& m, const MoovWriter& writer, const Bytes& moov, const std::vector<Moved>& moved,
                 const std::map<std::size_t, const MkvTrackFrames*>& fresh, FileReader& reader, const fs::path& target) {
    std::map<std::size_t, FileReader> sources;
    for (const auto& [i, f] : fresh) sources.try_emplace(i, f->file);
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    if (!out) throw std::runtime_error("mp4: cannot open " + target.string() + " for writing");
    std::size_t next = 0;
    for (std::size_t b = 0; b < m.top.size(); ++b) {
        const mp4::Box& box = m.top[b];
        const std::uint64_t end = box.start + box.total_size;
        if (b == m.moov) {
            out.write(reinterpret_cast<const char*>(moov.data()), static_cast<std::streamsize>(moov.size()));
            continue;
        }
        std::array<std::uint8_t, 16> header{};
        std::memcpy(header.data(), reader.read(box.start, static_cast<std::size_t>(box.header_size)), static_cast<std::size_t>(box.header_size));
        const std::uint64_t size = static_cast<std::uint64_t>(static_cast<std::int64_t>(box.total_size) + writer.shift(box.start, end));
        if (box.header_size == 16) {
            write_be64(&header[8], size);
        } else if (box.explicit_size) {
            require(size <= std::numeric_limits<std::uint32_t>::max());
            write_be32(header.data(), static_cast<std::uint32_t>(size));
        }
        out.write(reinterpret_cast<const char*>(header.data()), static_cast<std::streamsize>(box.header_size));
        std::uint64_t at = box.payload_start();
        for (; next < moved.size() && moved[next].start < end; ++next) {
            const Moved& s = moved[next];
            require(s.start >= at && s.start + s.size <= end);
            reader.copy(out, at, s.start);
            out.write(reinterpret_cast<const char*>(sources.at(s.track).read(s.source, s.fresh)), s.fresh);
            at = s.start + s.size;
        }
        reader.copy(out, at, end);
    }
    // what's left after the last box is too short to be one
    reader.copy(out, m.top.back().start + m.top.back().total_size, m.file_size);
    out.close();
    if (!out) throw std::runtime_error("mp4: cannot write " + target.string());
}

bool pack(const fs::path& input, const fs::path& output, const ProcessingOptions& options, const std::string_view tag) {
    std::ifstream in(input, std::ios::binary);
    if (!in) throw std::runtime_error("mp4: cannot open " + input.string());
    const std::optional<Movie> movie = read_movie(in);
    if (!movie) return false;
    const Movie& m = *movie;
    std::vector<std::uint64_t> tables;
    for (const Mp4Track& t : m.tracks) tables.push_back(m.top[m.moov].start + t.offset_table);
    require(!mp4::has_fixed_offsets(in, m.top, m.file_size, {}, std::move(tables)));

    // frames of other lengths would need other tables of durations and chunks
    std::set<std::uint64_t> all;
    for (std::size_t i = 0; i < m.tracks.size(); ++i) all.insert(i + 1);
    MkvAudio audio(input, options, tag, std::move(all));
    FileReader reader(input);
    for (std::size_t i = 0; i < m.tracks.size(); ++i) {
        const Mp4Track& t = m.tracks[i];
        const MkvTrackInfo info{.number = i + 1, .codec = t.codec, .codec_private = t.codec_private};
        for (std::size_t s = 0; s < t.starts.size(); ++s) audio.add(info, {.data = reader.read(t.starts[s], t.sizes[s]), .size = t.sizes[s]});
    }
    const std::vector<MkvTrackFrames> smaller = audio.finish();

    std::map<std::size_t, const MkvTrackFrames*> fresh;
    std::vector<Moved> moved;
    for (const MkvTrackFrames& f : smaller) {
        const std::size_t i = static_cast<std::size_t>(f.number - 1);
        const Mp4Track& t = m.tracks[i];
        require(f.sizes.size() == t.sizes.size());
        // a table of sizes may be needed where one number was enough
        std::int64_t gain = static_cast<std::int64_t>(t.sizes_box->size) - static_cast<std::int64_t>(kSampleSizeHeader + f.sizes.size() * 4);
        for (std::size_t s = 0; s < t.sizes.size(); ++s) gain += static_cast<std::int64_t>(t.sizes[s]) - static_cast<std::int64_t>(f.sizes[s]);
        if (gain <= 0) continue;
        fresh.emplace(i, &f);
        std::uint64_t source = 0;
        for (std::size_t s = 0; s < t.sizes.size(); ++s) {
            moved.push_back({.start = t.starts[s], .size = t.sizes[s], .fresh = f.sizes[s], .track = static_cast<std::uint32_t>(i), .source = source});
            source += f.sizes[s];
        }
    }
    if (fresh.empty()) return false;
    std::ranges::sort(moved, {}, &Moved::start);
    MoovWriter writer(m, fresh, moved);
    const Bytes moov = writer.write();

    fs::path target = output;
    if (input == output) target += ".audio";
    try {
        write_movie(m, writer, moov, moved, fresh, reader, target);
    } catch (...) {
        std::error_code ec;
        fs::remove(target, ec);
        throw;
    }
    in.close();
    reader = FileReader({});
    if (target != output) fs::rename(target, output);
    return true;
}

/// @brief Compares two files' boxes, except for what the tables say of samples and chunks.
class SameMovie {
public:
    SameMovie(const Movie& a, const Movie& b) : a_(a), b_(b) {
        for (const auto& [m, skip] : {std::pair{&a_, &skip_a_}, std::pair{&b_, &skip_b_}}) {
            for (const Mp4Track& t : m->tracks) {
                skip->push_back(t.offsets_box->start);
                if (!t.codec.empty()) skip->push_back(t.sizes_box->start);
            }
        }
    }

    [[nodiscard]] bool boxes(const Node& a, const Node& b) const {
        if (a.type != b.type) return false;
        if (!is_container(a.type)) {
            const bool skipped = std::ranges::find(skip_a_, a.start) != skip_a_.end();
            if (skipped != (std::ranges::find(skip_b_, b.start) != skip_b_.end())) return false;
            return skipped || leaf(a, b);
        }
        const auto x = children(a_.data, a.payload(), a.end()), y = children(b_.data, b.payload(), b.end());
        if (x.size() != y.size()) return false;
        for (std::size_t i = 0; i < x.size(); ++i) {
            if (!boxes(x[i], y[i])) return false;
        }
        return equal(x.empty() ? a.payload() : x.back().end(), a.end(), y.empty() ? b.payload() : y.back().end(), b.end());
    }

private:
    [[nodiscard]] bool equal(const std::size_t a, const std::size_t a_end, const std::size_t b, const std::size_t b_end) const {
        return a_end - a == b_end - b && std::equal(a_.data.begin() + static_cast<std::ptrdiff_t>(a), a_.data.begin() + static_cast<std::ptrdiff_t>(a_end),
                                                    b_.data.begin() + static_cast<std::ptrdiff_t>(b));
    }

    // the smallest and largest frame of a FLAC track can differ
    [[nodiscard]] bool leaf(const Node& a, const Node& b) const {
        std::size_t x = a.start, y = b.start;
        for (std::size_t i = 0; i < a_.tracks.size() && a.type == "stsd"; ++i) {
            const std::size_t at = a_.tracks[i].streaminfo, to = b_.tracks[i].streaminfo;
            if (at == 0 || at < a.start || at >= a.end()) continue;
            if (to < b.start || to >= b.end() || !equal(x, at + 8, y, to + 8)) return false;
            x = at + 14;
            y = to + 14;
        }
        return equal(x, a.end(), y, b.end());
    }

    const Movie& a_;
    const Movie& b_;
    std::vector<std::size_t> skip_a_, skip_b_;
};

bool same_bytes_at(FileReader& a, FileReader& b, std::uint64_t x, const std::uint64_t x_end, std::uint64_t y, const std::uint64_t y_end) {
    if (x_end - x != y_end - y) return false;
    while (x < x_end) {
        const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(1 << 20, x_end - x));
        if (std::memcmp(a.read(x, n), b.read(y, n), n) != 0) return false;
        x += n;
        y += n;
    }
    return true;
}

/// @brief The samples of the compressed tracks in the order of the file, and where everything else is in relation to them.
struct Layout {
    std::vector<std::tuple<std::uint64_t, std::uint64_t, std::size_t, std::size_t>> samples;  ///< start, end, track, number

    explicit Layout(const Movie& m) {
        for (std::size_t t = 0; t < m.tracks.size(); ++t) {
            const Mp4Track& track = m.tracks[t];
            for (std::size_t s = 0; s < track.starts.size(); ++s) samples.emplace_back(track.starts[s], track.starts[s] + track.sizes[s], t, s);
        }
        std::ranges::sort(samples);
    }

    /// @brief The box, how many samples come before, and how far it is from the last of them or the start of the box.
    [[nodiscard]] std::tuple<std::size_t, std::size_t, std::uint64_t> place(const Movie& m, const std::uint64_t position) const {
        std::size_t box = 0;
        while (box + 1 < m.top.size() && m.top[box + 1].start <= position) ++box;
        const auto before = static_cast<std::size_t>(std::ranges::lower_bound(samples, position, {}, [](const auto& s) { return std::get<0>(s); }) - samples.begin());
        const std::uint64_t base = std::max(m.top[box].start, before == 0 ? 0 : std::get<1>(samples[before - 1]));
        return {box, before, position - base};
    }
};

bool same_audio(FileReader& a, FileReader& b, const Mp4Track& x, const Mp4Track& y) {
    const auto digest = [](FileReader& file, const Mp4Track& t) -> std::optional<mkv::Digest> {
        const auto decoder = AudioFrames::for_track(t.codec, t.codec_private);
        if (!decoder) return std::nullopt;
        for (std::size_t s = 0; s < t.starts.size(); ++s) {
            if (decoder->decode(file.read(t.starts[s], t.sizes[s]), t.sizes[s]) != t.sizes[s]) return std::nullopt;
        }
        return decoder->audio();
    };
    if (x.sizes == y.sizes) {
        std::size_t s = 0;
        while (s < x.sizes.size() && std::memcmp(a.read(x.starts[s], x.sizes[s]), b.read(y.starts[s], y.sizes[s]), x.sizes[s]) == 0) ++s;
        if (s == x.sizes.size()) return true;
    }
    const auto was = digest(a, x);
    return was && was == digest(b, y);
}

bool same(const fs::path& a, const fs::path& b) {
    std::ifstream in_a(a, std::ios::binary), in_b(b, std::ios::binary);
    if (!in_a || !in_b) return false;
    const auto was = read_movie(in_a), is = read_movie(in_b);
    if (!was || !is || was->tracks.size() != is->tracks.size() || was->top.size() != is->top.size()) return false;
    if (!SameMovie(*was, *is).boxes({.type = "moov", .size = was->data.size()}, {.type = "moov", .size = is->data.size()})) return false;

    const Layout x(*was), y(*is);
    if (x.samples.size() != y.samples.size()) return false;
    FileReader read_a(a), read_b(b);
    for (std::size_t i = 0; i < was->tracks.size(); ++i) {
        const Mp4Track &t = was->tracks[i], &u = is->tracks[i];
        if (t.codec != u.codec || t.count != u.count || t.chunk_samples != u.chunk_samples) return false;
        for (std::uint32_t c = 0; c < t.chunk_count; ++c) {
            if (x.place(*was, was->chunk_offset(t, c)) != y.place(*is, is->chunk_offset(u, c))) return false;
        }
        if (!t.codec.empty() && !same_audio(read_a, read_b, t, u)) return false;
    }

    std::size_t s = 0;
    for (std::size_t i = 0; i < was->top.size(); ++i) {
        const mp4::Box &p = was->top[i], &q = is->top[i];
        if (p.fourcc != q.fourcc || p.header_size != q.header_size) return false;
        if (i == was->moov) continue;
        std::uint64_t at = p.payload_start(), to = q.payload_start();
        const std::uint64_t end = p.start + p.total_size;
        for (; s < x.samples.size() && std::get<0>(x.samples[s]) < end; ++s) {
            const auto& [start_a, end_a, track_a, number_a] = x.samples[s];
            const auto& [start_b, end_b, track_b, number_b] = y.samples[s];
            if (track_a != track_b || number_a != number_b || start_a < at || start_b < to || !same_bytes_at(read_a, read_b, at, start_a, to, start_b)) return false;
            at = end_a;
            to = end_b;
        }
        const std::uint64_t end_b = q.start + q.total_size;
        if (end < at || end_b < to || !same_bytes_at(read_a, read_b, at, end, to, end_b)) return false;
    }
    const std::uint64_t tail_a = was->top.back().start + was->top.back().total_size, tail_b = is->top.back().start + is->top.back().total_size;
    return same_bytes_at(read_a, read_b, tail_a, was->file_size, tail_b, is->file_size);
}

} // namespace

LosslessStep mp4_audio_step(const ProcessingOptions& options, const std::string_view tag) {
    return {.run = [options, tag](const fs::path& input, const fs::path& output) {
                try {
                    return pack(input, output, options, tag);
                } catch (const Unsupported&) {
                    Logger::log(LogLevel::Info, "Sample tables chisel can't follow, MP3 and FLAC tracks left as they are: " + input.string(), tag);
                } catch (const mp4::Damaged& e) {
                    Logger::log(LogLevel::Info, "Damaged MP4 (" + std::string(e.what()) + "), MP3 and FLAC tracks left as they are: " + input.string(), tag);
                }
                return false;
            },
            .same = [](const fs::path& a, const fs::path& b) {
                try {
                    return same(a, b);
                } catch (const Unsupported&) {
                    return false;
                } catch (const mp4::Damaged&) {
                    return false;
                }
            }};
}

} // namespace chisel
