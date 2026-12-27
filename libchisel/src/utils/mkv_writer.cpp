//
// Created by Giuseppe Francione on 24/12/26.
//

#include "../../include/mkv_writer.hpp"
#include "../../include/thread_pool.hpp"
#include "../../include/zopfli_compressor.hpp"
#include "mkv_elements.hpp"
#include <atomic>
#include <bit>
#include <charconv>
#include <cstring>
#include <fstream>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <stdexcept>
#include <string_view>

namespace chisel {

using namespace mkv;

namespace {

using Bytes = std::vector<std::uint8_t>;

constexpr std::uint32_t kTag = 0x7373;
constexpr std::uint32_t kTargets = 0x63C0;
constexpr std::uint32_t kTagTrackUid = 0x63C5;
constexpr std::uint32_t kSimpleTag = 0x67C8;
constexpr std::uint32_t kTagName = 0x45A3;
constexpr std::uint32_t kTagString = 0x4487;
constexpr std::uint32_t kCueDuration = 0xB2;
constexpr std::uint32_t kCueBlockNumber = 0x5378;
constexpr std::uint32_t kTrackTimestampScale = 0x23314F;
constexpr std::uint32_t kDefaultDuration = 0x23E383;
constexpr std::uint32_t kCueCodecState = 0xEA;
constexpr std::uint32_t kCueTimeId = 0xB3;
constexpr std::uint32_t kVideo = 0xE0;
constexpr std::uint32_t kPixelWidth = 0xB0;
constexpr std::uint32_t kPixelHeight = 0xBA;
constexpr std::uint32_t kDisplayWidth = 0x54B0;
constexpr std::uint32_t kDisplayHeight = 0x54BA;
constexpr std::uint32_t kDisplayUnit = 0x54B2;
constexpr std::uint32_t kPixelCrops[] = {0x54AA, 0x54BB, 0x54CC, 0x54DD};
constexpr std::uint32_t kAudio = 0xE1;
constexpr std::uint32_t kSamplingFrequency = 0xB5;
constexpr std::uint32_t kOutputSamplingFrequency = 0x78B5;
constexpr std::uint32_t kReferencePriority = 0xFA;
constexpr std::uint32_t kSlices = 0x8E;
constexpr std::size_t kMaxHeader = 255;              ///< longest run of bytes taken off the frames of a track
constexpr std::uint64_t kMaxPacked = 1ull << 30;     ///< most subtitle data held in memory

enum class Kind : std::uint8_t { Master, Uint, Float, Text };

/**
 * @brief How an element's data can be written shorter, and the value that needs no element at all.
 */
struct Shape {
    std::uint32_t id;
    Kind kind;
    std::optional<double> number;  ///< default of a Uint or Float
    std::string_view text;         ///< default of a Text
};

constexpr auto M = Kind::Master;
constexpr auto U = Kind::Uint;
constexpr auto F = Kind::Float;
constexpr auto T = Kind::Text;

// anything else is copied as it is
constexpr Shape kShapes[] = {
    // ebml header
    {0x4286, U, 1, {}}, {0x42F7, U, 1, {}}, {0x42F2, U, 4, {}}, {0x42F3, U, 8, {}}, {0x4287, U, {}, {}}, {0x4285, U, {}, {}},
    // info
    {0x6924, M, {}, {}}, {0x69FC, U, {}, {}}, {0x69BF, U, {}, {}}, {0x2AD7B1, U, 1000000, {}}, {0x4489, F, {}, {}},
    // tracks
    {0xAE, M, {}, {}}, {0xD7, U, {}, {}}, {0x73C5, U, {}, {}}, {0x83, U, {}, {}}, {0xB9, U, 1, {}}, {0x88, U, 1, {}},
    {0x55AA, U, 0, {}}, {0x55AB, U, {}, {}}, {0x55AC, U, {}, {}}, {0x55AD, U, {}, {}}, {0x55AE, U, {}, {}}, {0x55AF, U, {}, {}},
    {0x9C, U, 1, {}}, {0x6DE7, U, 0, {}}, {0x6DF8, U, {}, {}}, {0x23E383, U, {}, {}}, {0x234E7A, U, {}, {}},
    {0x23314F, F, 1, {}}, {0x55EE, U, 0, {}}, {0x41E4, M, {}, {}}, {0x22B59C, T, {}, "eng"}, {0xAA, U, 1, {}},
    {0x56AA, U, 0, {}}, {0x56BB, U, 0, {}}, {0x6624, M, {}, {}}, {0x66FC, U, {}, {}}, {0x66BF, U, {}, {}}, {0x41F0, U, {}, {}},
    {0x41E7, U, 0, {}}, {0x7446, U, {}, {}}, {0x6FAB, U, {}, {}}, {0xC6, U, 0, {}},
    {0xE0, M, {}, {}}, {0x9A, U, 0, {}}, {0x9D, U, 2, {}}, {0x53B8, U, 0, {}}, {0x53C0, U, 0, {}}, {0xB0, U, {}, {}}, {0xBA, U, {}, {}},
    {0x54AA, U, 0, {}}, {0x54BB, U, 0, {}}, {0x54CC, U, 0, {}}, {0x54DD, U, 0, {}}, {0x54B0, U, {}, {}}, {0x54BA, U, {}, {}},
    {0x54B2, U, 0, {}}, {0x54B3, U, 0, {}}, {0x2383E3, F, {}, {}}, {0x55B0, M, {}, {}}, {0x55B1, U, 2, {}}, {0x55B2, U, 0, {}}, {0x55B3, U, {}, {}}, {0x55B4, U, {}, {}},
    {0x55B5, U, {}, {}}, {0x55B6, U, {}, {}}, {0x55B7, U, 0, {}}, {0x55B8, U, 0, {}}, {0x55B9, U, 0, {}}, {0x55BA, U, 2, {}},
    {0x55BB, U, 2, {}}, {0x55BC, U, {}, {}}, {0x55BD, U, {}, {}}, {0x55D0, M, {}, {}}, {0x55D1, F, {}, {}}, {0x55D2, F, {}, {}},
    {0x55D3, F, {}, {}}, {0x55D4, F, {}, {}}, {0x55D5, F, {}, {}}, {0x55D6, F, {}, {}}, {0x55D7, F, {}, {}}, {0x55D8, F, {}, {}},
    {0x55D9, F, {}, {}}, {0x55DA, F, {}, {}}, {0x7670, M, {}, {}}, {0x7671, U, 0, {}}, {0x7673, F, 0, {}}, {0x7674, F, 0, {}}, {0x7675, F, 0, {}},
    {0xE1, M, {}, {}}, {0xB5, F, 8000, {}}, {0x78B5, F, {}, {}}, {0x9F, U, 1, {}}, {0x6264, U, {}, {}}, {0x52F1, U, 0, {}},
    {0xE2, M, {}, {}}, {0xE3, M, {}, {}}, {0xE4, M, {}, {}}, {0xE5, U, {}, {}}, {0xE6, U, {}, {}}, {0xE9, M, {}, {}}, {0xED, U, {}, {}},
    // chapters
    {0x45B9, M, {}, {}}, {0x45BC, U, {}, {}}, {0x45BD, U, 0, {}}, {0x45DB, U, 0, {}}, {0x45DD, U, 0, {}}, {0xB6, M, {}, {}},
    {0x73C4, U, {}, {}}, {0x91, U, {}, {}}, {0x92, U, {}, {}}, {0x98, U, 0, {}}, {0x4598, U, 1, {}}, {0x63C3, U, {}, {}},
    {0x8F, M, {}, {}}, {0x89, U, {}, {}}, {0x80, M, {}, {}}, {0x437C, T, {}, "eng"}, {0x6944, M, {}, {}}, {0x6911, M, {}, {}},
    {0x6955, U, 0, {}}, {0x6922, U, {}, {}}, {0x6EBC, U, {}, {}},
    // attachments
    {0x61A7, M, {}, {}}, {0x46AE, U, {}, {}},
    // tags
    {kTag, M, {}, {}}, {kTargets, M, {}, {}}, {0x68CA, U, 50, {}}, {kTagTrackUid, U, 0, {}}, {0x63C9, U, 0, {}}, {0x63C4, U, 0, {}},
    {0x63C6, U, 0, {}}, {kSimpleTag, M, {}, {}}, {0x447A, T, {}, "und"}, {0x4484, U, 1, {}},
    // block groups
    {0x75A1, M, {}, {}}, {0xA6, M, {}, {}}, {0xEE, U, 1, {}}, {0x8E, M, {}, {}}, {0xE8, M, {}, {}},
    {0xCC, U, 0, {}}, {0xCD, U, 0, {}}, {0xCB, U, 0, {}}, {0xCE, U, 0, {}}, {0xCF, U, 0, {}},
};

const Shape* shape_of(const std::uint32_t id) {
    static const auto by_id = [] {
        std::map<std::uint32_t, const Shape*> m;
        for (const auto& s : kShapes) m[s.id] = &s;
        return m;
    }();
    const auto it = by_id.find(id);
    return it == by_id.end() ? nullptr : it->second;
}

/**
 * @brief Tells whether every element in p[0..len) can be read, and those inside them.
 *
 * Damaged tags do little harm at the end of a file, where they often are: in front of
 * the clusters they make readers lose their place. The limit keeps the recursion short.
 */
bool well_formed(const std::uint8_t* p, const std::size_t len, const unsigned depth = 0) {
    constexpr unsigned kDeepest = 32;
    return depth < kDeepest && for_children(p, len, [&](const std::uint32_t id, const std::uint8_t* d, const std::size_t n) {
        const Shape* shape = shape_of(id);
        return shape == nullptr || shape->kind != Kind::Master || well_formed(d, n, depth + 1);
    });
}

unsigned uint_length(const std::uint64_t v) {
    return std::max(1u, (static_cast<unsigned>(std::bit_width(v)) + 7) / 8);
}

unsigned vint_length(const std::uint64_t v) {
    unsigned n = 1;
    // all ones is reserved
    while (n < 8 && v >= (1ull << (7 * n)) - 1) ++n;
    return n;
}

void put_number(Bytes& out, const std::uint64_t v, const unsigned length) {
    for (unsigned i = length; i-- > 0;) out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}

void put_id(Bytes& out, const std::uint32_t id) { put_number(out, id, uint_length(id)); }

void put_vint(Bytes& out, const std::uint64_t v, const unsigned length) { put_number(out, v | 1ull << (7 * length), length); }

void put_vint(Bytes& out, const std::uint64_t v) { put_vint(out, v, vint_length(v)); }

void put_bytes(Bytes& out, const std::uint8_t* p, const std::size_t n) {
    if (n != 0) out.insert(out.end(), p, p + n);
}

void put_element(Bytes& out, const std::uint32_t id, const std::uint8_t* p, const std::size_t n) {
    put_id(out, id);
    put_vint(out, n);
    put_bytes(out, p, n);
}

void put_element(Bytes& out, const std::uint32_t id, const Bytes& data) { put_element(out, id, data.data(), data.size()); }

void put_uint(Bytes& out, const std::uint32_t id, const std::uint64_t v, const unsigned length) {
    put_id(out, id);
    put_vint(out, length);
    put_number(out, v, length);
}

void put_uint(Bytes& out, const std::uint32_t id, const std::uint64_t v) { put_uint(out, id, v, uint_length(v)); }

void put_int(Bytes& out, const std::uint32_t id, const std::int64_t v) {
    unsigned n = 1;
    while (n < 8 && (v < -(1ll << (8 * n - 1)) || v >= 1ll << (8 * n - 1))) ++n;
    put_uint(out, id, static_cast<std::uint64_t>(v), n);
}

double float_value(const std::uint8_t* d, const std::size_t n) {
    const std::uint64_t bits = unsigned_value(d, n);
    return n == 8 ? std::bit_cast<double>(bits) : std::bit_cast<float>(static_cast<std::uint32_t>(bits));
}

/**
 * @brief What a track's display size and output rate are when nothing says it: the size and rate it's stored at.
 */
struct Implied {
    std::optional<std::uint64_t> width;
    std::optional<std::uint64_t> height;
    double rate = 8000;

    void read_video(const std::uint8_t* p, const std::size_t len) {
        bool plain = true;
        std::optional<std::uint64_t> display_width;
        std::optional<std::uint64_t> display_height;
        for_children(p, len, [&](const std::uint32_t id, const std::uint8_t* d, const std::size_t n) {
            if (id == kPixelWidth) width = unsigned_value(d, n);
            else if (id == kPixelHeight) height = unsigned_value(d, n);
            else if (id == kDisplayWidth) display_width = unsigned_value(d, n);
            else if (id == kDisplayHeight) display_height = unsigned_value(d, n);
            // not every reader takes the crop into account
            else if (id == kDisplayUnit || std::ranges::find(kPixelCrops, id) != std::end(kPixelCrops)) plain = plain && unsigned_value(d, n) == 0;
            return true;
        });
        // nor one display dimension without the other
        plain = plain && display_width.value_or(width.value_or(0)) == width && display_height.value_or(height.value_or(0)) == height;
        if (!plain) width.reset(), height.reset();
    }

    void read_audio(const std::uint8_t* p, const std::size_t len) {
        for_children(p, len, [&](const std::uint32_t id, const std::uint8_t* d, const std::size_t n) {
            if (id == kSamplingFrequency && (n == 4 || n == 8)) rate = float_value(d, n);
            return true;
        });
    }

    [[nodiscard]] bool covers(const std::uint32_t id, const std::uint8_t* d, const std::size_t n) const {
        if (id == kDisplayWidth) return width && n > 0 && n <= 8 && unsigned_value(d, n) == *width;
        if (id == kDisplayHeight) return height && n > 0 && n <= 8 && unsigned_value(d, n) == *height;
        return id == kOutputSamplingFrequency && (n == 4 || n == 8) && float_value(d, n) == rate;
    }
};

/**
 * @brief Writes the children of a master element again, each in its shortest form.
 * @param replace Called first with (id, data, size): true when it dealt with the child itself.
 */
template <typename Replace>
bool put_children(Bytes& out, const std::uint8_t* p, const std::size_t len, Replace replace) {
    return for_children(p, len, [&](const std::uint32_t id, const std::uint8_t* d, const std::size_t n) {
        if (id == kVoid || id == kCrc32 || replace(id, d, n)) return true;
        const Shape* shape = shape_of(id);
        if (shape == nullptr || n == 0) {
            put_element(out, id, d, n);
            return true;
        }
        switch (shape->kind) {
            case Kind::Master: {
                Bytes inner;
                if (!put_children(inner, d, n, replace)) return false;
                put_element(out, id, inner);
                return true;
            }
            case Kind::Uint: {
                if (n > 8) {
                    put_element(out, id, d, n);
                    return true;
                }
                const std::uint64_t v = unsigned_value(d, n);
                if (shape->number && v == static_cast<std::uint64_t>(*shape->number)) return true;
                put_uint(out, id, v);
                return true;
            }
            case Kind::Float: {
                if (n != 8 && n != 4) {
                    put_element(out, id, d, n);
                    return true;
                }
                const std::uint64_t bits = unsigned_value(d, n);
                const double v = float_value(d, n);
                if (shape->number && v == *shape->number) return true;
                const auto narrow = static_cast<float>(v);
                if (n == 8 && std::bit_cast<std::uint64_t>(static_cast<double>(narrow)) == bits) {
                    put_uint(out, id, std::bit_cast<std::uint32_t>(narrow), 4);
                } else {
                    put_element(out, id, d, n);
                }
                return true;
            }
            case Kind::Text: {
                const std::string_view text(reinterpret_cast<const char*>(d), strnlen(reinterpret_cast<const char*>(d), n));
                if (text != shape->text) put_element(out, id, d, text.size());
                return true;
            }
        }
        return true;
    });
}

bool put_children(Bytes& out, const std::uint8_t* p, const std::size_t len) {
    return put_children(out, p, len, [](std::uint32_t, const std::uint8_t*, std::size_t) { return false; });
}

struct Level1 {
    std::uint32_t id = 0;
    Bytes data;
};

struct Cluster {
    std::uint64_t position = 0;  ///< relative to the segment data
    std::uint64_t data = 0;      ///< offset in the file
    std::uint64_t size = 0;
};

struct CuePosition {
    std::uint64_t track = 0;
    std::uint64_t cluster = 0;
    std::optional<std::uint64_t> block;
    Bytes rest;  ///< the other children, already written
    bool numbered = false;  ///< the block is given by its number too
};

struct Cue {
    std::uint64_t time = 0;
    std::vector<CuePosition> positions;
    bool redivided = false;    ///< for a track with frames of other lengths: placed once they're written
    unsigned time_length = 0;  ///< in bytes, when it can't change
};

/// @brief A block one of those frames was written to.
struct Placed {
    std::int64_t time = 0;
    std::uint64_t cluster = 0;  ///< the source's
    std::uint64_t at = 0;       ///< in the new cluster's data
};

struct TrackState {
    MkvTrackInfo info;
    Bytes header;                 ///< bytes the source took off every frame
    bool zlib = false;
    bool bitmap = false;          ///< subtitles made of pictures, which deflate well
    bool selected = false;
    bool own_time = false;        ///< its timestamps are in a unit of its own
    std::uint64_t frames = 0;
    std::uint64_t bytes = 0;
    std::optional<Bytes> common;  ///< what every frame starts with, the removed header included
    std::uint64_t shortest = ~0ull;
    std::vector<Bytes> packed;    ///< frames to deflate, then deflated
    std::uint64_t packed_bytes = 0;

    std::optional<MkvTrackFrames> replacement;
    Bytes new_header;
    bool new_zlib = false;
    std::ifstream source;         ///< the replacement's file
    std::size_t next = 0;
    std::uint64_t passed = 0;     ///< frames of the source whose block was reached, when the new ones have other lengths
    std::uint64_t next_start = 0; ///< the samples before the next of those new ones
    std::vector<Placed> placed;   ///< their blocks, which the cues have to point at

    [[nodiscard]] bool redivided() const { return replacement && !replacement->lengths.empty(); }
    [[nodiscard]] std::uint64_t frames_out() const { return replacement ? replacement->sizes.size() : frames; }

    void add_common(const std::uint8_t* p, const std::size_t n) {
        shortest = std::min<std::uint64_t>(shortest, header.size() + n);
        if (!common) {
            common = header;
            put_bytes(*common, p, std::min(n, kMaxHeader));
            if (common->size() > kMaxHeader) common->resize(std::max(kMaxHeader, header.size()));
            return;
        }
        // the removed header is the same for all of them
        std::size_t same = header.size();
        const std::size_t limit = std::min(common->size(), header.size() + n);
        while (same < limit && (*common)[same] == p[same - header.size()]) ++same;
        common->resize(same);
    }
};

Bytes header_removal(const Bytes& header) {
    Bytes compression;
    put_uint(compression, kCompAlgo, 3);
    put_element(compression, kCompSettings, header);
    Bytes encoding, encodings, out;
    put_element(encoding, kCompression, compression);
    put_element(encodings, kContentEncoding, encoding);
    put_element(out, kContentEncodings, encodings);
    return out;
}

Bytes zlib_encoding() {
    Bytes compression;
    put_uint(compression, kCompAlgo, 0);
    Bytes encoding, encodings, out;
    put_element(encoding, kCompression, compression);
    put_element(encodings, kContentEncoding, encoding);
    put_element(out, kContentEncodings, encodings);
    return out;
}

std::string text_of(const std::uint8_t* d, const std::size_t n) {
    return {reinterpret_cast<const char*>(d), strnlen(reinterpret_cast<const char*>(d), n)};
}

// "01:23:45.678000000" as nanoseconds
std::optional<std::uint64_t> duration_of(const std::string_view s) {
    std::uint64_t h = 0, m = 0, sec = 0, ns = 0;
    const char* p = s.data();
    const char* end = p + s.size();
    const auto number = [&](std::uint64_t& v, const char after) {
        const auto r = std::from_chars(p, end, v);
        if (r.ec != std::errc{}) return false;
        p = r.ptr;
        if (after == '\0') return p == end;
        if (p == end || *p != after) return false;
        ++p;
        return true;
    };
    if (s.size() < 10 || s[s.size() - 10] != '.' || !number(h, ':') || !number(m, ':') || !number(sec, '.') || !number(ns, '\0')) return std::nullopt;
    return ((h * 60 + m) * 60 + sec) * 1000000000 + ns;
}

} // namespace

struct MkvRewriter::Impl {
    fs::path input;
    FileReader file;
    std::string problem;

    Bytes ebml;
    bool webm = false;
    bool seek_head = false;
    bool cues_first = false;
    std::uint64_t segment_data = 0;
    std::uint64_t largest_cluster = 0;
    std::uint64_t scale = kUsualScale;
    std::int64_t cluster_time = 0;  ///< of the cluster being read
    std::vector<Level1> elements;
    std::vector<Cluster> clusters;
    std::vector<Cue> cues;
    std::map<std::uint64_t, TrackState> tracks;
    std::map<std::uint64_t, Bytes> attachments;  ///< new data, by the attached file's place among them
    Bytes extra;                    ///< a cluster for the new frames that start too late for the one being written
    std::int64_t extra_time = 0;

    explicit Impl(fs::path path) : input(std::move(path)), file(input) {}

    bool fail(std::string why) {
        if (problem.empty()) problem = std::move(why);
        return false;
    }

    bool read_ebml_header(std::uint64_t& at);
    bool read_tracks(const Level1& element, const Select& select);
    bool read_track(const std::uint8_t* p, std::size_t len, const Select& select);
    bool read_cues(const Level1& element);
    bool find_cluster_end(std::uint64_t data, std::uint64_t segment_end, std::uint64_t& end);
    bool scan_cluster(const Bytes& data, const FrameSink& sink);
    bool scan_block(const std::uint8_t* p, std::size_t n, const FrameSink& sink, bool plain);
    void read_info(const Level1& element);
    bool can_redivide(std::uint64_t track) const;
    bool zlib_frames_inflate() const;
    bool scan(const Select& select, const FrameSink& sink);

    std::vector<std::uint64_t> matching_attachments(std::uint64_t uid, const std::string& name, const std::string& media_type) const;
    void deflate_subtitles(const ProcessingOptions& options);
    void read_replacements();
    bool put_tracks(Bytes& out, const Level1& element);
    void put_tags(Bytes& out, const Level1& element);
    void put_block(Bytes& out, std::uint32_t id, const BlockView& block, Bytes& scratch);
    bool put_redivided(Bytes& out, std::uint32_t id, const BlockView& block, std::uint64_t cluster, Bytes& scratch);
    void split_redivided_cues();
    void place_redivided_cues(bool fixed);
    bool put_cluster(Bytes& out, const Bytes& data, std::uint64_t position,
                     std::map<std::pair<std::uint64_t, std::uint64_t>, std::uint64_t>& blocks);
    void put_attachments(Bytes& out, const Level1& element);
    bool write(const fs::path& output, const ProcessingOptions* options);
};

bool MkvRewriter::Impl::read_ebml_header(std::uint64_t& at) {
    std::uint32_t id = 0;
    std::uint64_t size = 0, head = 0;
    if (!file.ok() || !file.header(0, id, size, head) || id != kEbmlHeader || size > 4096) return fail("not a Matroska file");
    Bytes data(static_cast<std::size_t>(size));
    if (!file.read(head, data.data(), data.size())) return fail("truncated file");
    std::string type;
    Bytes inner;
    const bool parsed = put_children(inner, data.data(), data.size(), [&](const std::uint32_t cid, const std::uint8_t* d, const std::size_t n) {
        if (cid == kDocType) type = text_of(d, n);
        return false;
    });
    if (!parsed || (type != "matroska" && type != "webm")) return fail("unknown document type");
    webm = type == "webm";
    put_element(ebml, kEbmlHeader, inner);
    at = head + size;
    return true;
}

bool MkvRewriter::Impl::read_track(const std::uint8_t* p, const std::size_t len, const Select& select) {
    TrackState t;
    int encodings = 0;
    bool known = true;
    const bool parsed = for_children(p, len, [&](const std::uint32_t id, const std::uint8_t* d, const std::size_t n) {
        if (id == kTrackNumber) t.info.number = unsigned_value(d, n);
        else if (id == kTrackUid) t.info.uid = unsigned_value(d, n);
        else if (id == kCodecId) t.info.codec = text_of(d, n);
        else if (id == kCodecPrivate) t.info.codec_private.assign(d, d + n);
        else if (id == kTrackTimestampScale) t.own_time = float_value(d, n) != 1;
        if (id != kContentEncodings) return true;
        return for_children(d, n, [&](const std::uint32_t eid, const std::uint8_t* e, const std::size_t en) {
            if (eid != kContentEncoding) return true;
            ++encodings;
            std::uint64_t scope = 1, type = 0, algo = 0;
            const bool read = for_children(e, en, [&](const std::uint32_t cid, const std::uint8_t* c, const std::size_t cn) {
                if (cid == kEncodingScope) scope = unsigned_value(c, cn);
                else if (cid == kEncodingType) type = unsigned_value(c, cn);
                else if (cid == kCompression) {
                    return for_children(c, cn, [&](const std::uint32_t aid, const std::uint8_t* a, const std::size_t an) {
                        if (aid == kCompAlgo) algo = unsigned_value(a, an);
                        else if (aid == kCompSettings) t.header.assign(a, a + an);
                        return true;
                    });
                }
                return true;
            });
            known = known && scope == 1 && type == 0 && (algo == 0 || algo == 3);
            t.zlib = algo == 0;
            if (t.zlib) t.header.clear();
            return read;
        });
    });
    if (!parsed || t.info.number == 0) return fail("unreadable track entry");
    if (!known || encodings > 1) return fail("encrypted, cascaded, bzlib or lzo track");
    t.bitmap = t.info.codec == "S_VOBSUB" || t.info.codec == "S_HDMV/PGS" || t.info.codec == "S_DVBSUB";
    t.selected = select && select(t.info);
    const std::uint64_t number = t.info.number;
    if (!tracks.emplace(number, std::move(t)).second) return fail("two tracks with the same number");
    return true;
}

bool MkvRewriter::Impl::read_tracks(const Level1& element, const Select& select) {
    const bool parsed = for_children(element.data.data(), element.data.size(), [&](const std::uint32_t id, const std::uint8_t* d, const std::size_t n) {
        return id != kTrackEntry || read_track(d, n, select);
    });
    return parsed || fail("unreadable tracks");
}

bool MkvRewriter::Impl::read_cues(const Level1& element) {
    const bool parsed = for_children(element.data.data(), element.data.size(), [&](const std::uint32_t id, const std::uint8_t* d, const std::size_t n) {
        if (id != kCuePoint) return true;
        Cue cue;
        const bool read = for_children(d, n, [&](const std::uint32_t pid, const std::uint8_t* q, const std::size_t qn) {
            if (pid == kCueTimeId) cue.time = unsigned_value(q, qn);
            if (pid != kCueTrackPositions) return true;
            CuePosition position;
            const bool ok = for_children(q, qn, [&](const std::uint32_t cid, const std::uint8_t* v, const std::size_t vn) {
                if (cid == kCueTrack) position.track = unsigned_value(v, vn);
                else if (cid == kCueClusterPosition) position.cluster = unsigned_value(v, vn);
                else if (cid == kCueRelativePosition) position.block = unsigned_value(v, vn);
                else if (cid == kCueDuration) put_uint(position.rest, cid, unsigned_value(v, vn));
                else if (cid == kCueBlockNumber) {
                    if (const auto block = unsigned_value(v, vn); block != 1) {
                        put_uint(position.rest, cid, block);
                        position.numbered = true;
                    }
                } else if (cid == kCueCodecState) {
                    // a position in the file the writer doesn't follow
                    if (unsigned_value(v, vn) != 0) return fail("a cue with a codec state");
                } else if (cid != kVoid && cid != kCrc32) put_element(position.rest, cid, v, vn);
                return true;
            });
            if (ok) cue.positions.push_back(std::move(position));
            return ok;
        });
        if (read) cues.push_back(std::move(cue));
        return read;
    });
    return parsed || fail("unreadable cues");
}

// a cluster of unknown size ends at the next top level element
bool MkvRewriter::Impl::find_cluster_end(const std::uint64_t data, const std::uint64_t segment_end, std::uint64_t& end) {
    end = data;
    while (end < segment_end) {
        std::uint32_t id = 0;
        std::uint64_t size = 0, head = 0;
        if (!file.header(end, id, size, head)) return fail("unreadable data at offset " + std::to_string(end));
        if (is_level1(id)) break;
        if (size == kUnknownSize || head > segment_end - end || size > segment_end - end - head) return fail("unreadable cluster");
        end += head + size;
    }
    return true;
}

bool MkvRewriter::Impl::scan_block(const std::uint8_t* p, const std::size_t n, const FrameSink& sink, const bool plain) {
    BlockView block;
    if (!split_block(p, n, block)) return fail("unreadable block");
    const auto it = tracks.find(block.track);
    if (it == tracks.end()) return fail("block of undeclared track " + std::to_string(block.track));
    TrackState& t = it->second;
    const auto tick = static_cast<std::int64_t>(scale);
    MkvFrame view{.time = (cluster_time + block.timestamp) * tick, .tick = tick, .plain = plain};
    for (const auto& [frame, size] : block.frames) {
        ++t.frames;
        t.bytes += t.header.size() + size;
        if (t.zlib || (t.bitmap && !webm && t.packed_bytes <= kMaxPacked)) {
            t.packed_bytes += size;
            if (t.zlib && t.packed_bytes > kMaxPacked) return fail("too much subtitle data");
            t.packed.emplace_back(t.zlib ? Bytes{} : t.header);
            put_bytes(t.packed.back(), frame, size);
        }
        if (!t.zlib) t.add_common(frame, size);
        if (t.selected && sink && !t.zlib) {
            Bytes whole;
            view.data = frame;
            view.size = size;
            if (!t.header.empty()) {
                whole = t.header;
                put_bytes(whole, frame, size);
                view.data = whole.data();
                view.size = whole.size();
            }
            sink(t.info, view);
        }
        ++view.in_block;
    }
    return true;
}

void MkvRewriter::Impl::read_info(const Level1& element) {
    for_children(element.data.data(), element.data.size(), [&](const std::uint32_t id, const std::uint8_t* d, const std::size_t n) {
        if (id == kTimestampScale) scale = unsigned_value(d, n);
        return true;
    });
}

bool MkvRewriter::Impl::can_redivide(const std::uint64_t track) const {
    // a scale this large is no scale, and would overflow the times
    if (scale == 0 || scale > 1000000000 || tracks.at(track).own_time) return false;
    return std::ranges::none_of(cues, [&](const Cue& cue) {
        return std::ranges::any_of(cue.positions, [&](const CuePosition& p) { return p.track == track && p.numbered; });
    });
}

bool MkvRewriter::Impl::scan_cluster(const Bytes& data, const FrameSink& sink) {
    cluster_time = 0;
    const bool parsed = for_children(data.data(), data.size(), [&](const std::uint32_t id, const std::uint8_t* d, const std::size_t n) {
        if (id == kEncryptedBlock) return fail("encrypted block");
        if (id == kTimestamp) cluster_time = static_cast<std::int64_t>(unsigned_value(d, n));
        if (id == kSimpleBlock) return scan_block(d, n, sink, true);
        if (id != kBlockGroup) return true;
        int blocks = 0;
        bool plain = true;
        for_children(d, n, [&](const std::uint32_t gid, const std::uint8_t*, std::size_t) {
            plain = plain && (gid == kBlock || gid == kBlockDuration || gid == kVoid || gid == kCrc32);
            return true;
        });
        const bool read = for_children(d, n, [&](const std::uint32_t gid, const std::uint8_t* g, const std::size_t gn) {
            if (gid == kBlockAdditions) {
                return for_children(g, gn, [](const std::uint32_t mid, const std::uint8_t* m, const std::size_t mn) {
                    return mid != kBlockMore || for_children(m, mn, [](std::uint32_t, const std::uint8_t*, std::size_t) { return true; });
                });
            }
            if (gid != kBlock) return true;
            ++blocks;
            return scan_block(g, gn, sink, plain);
        });
        return read && blocks == 1;
    });
    return parsed || fail("unreadable cluster");
}

bool MkvRewriter::Impl::zlib_frames_inflate() const {
    std::vector<const Bytes*> frames;
    for (const auto& [number, t] : tracks) {
        if (!t.zlib) continue;
        for (const auto& frame : t.packed) frames.push_back(&frame);
    }
    std::atomic<bool> good = true;
    run_parallel(frames.size(), [&](const std::size_t i) {
        if (good && !inflate_all(frames[i]->data(), frames[i]->size())) good = false;
    });
    return good;
}

bool MkvRewriter::Impl::scan(const Select& select, const FrameSink& sink) {
    std::uint64_t at = 0;
    if (!read_ebml_header(at)) return false;
    std::uint32_t id = 0;
    std::uint64_t size = 0, head = 0;
    if (!file.header(at, id, size, head) || id != kSegment) return fail("no segment");
    at += head;
    segment_data = at;
    if (size != kUnknownSize && size > file.size() - std::min(file.size(), at)) return fail("the segment runs past the end of the file");
    const std::uint64_t segment_end = size == kUnknownSize ? file.size() : at + size;
    if (segment_end < file.size()) return fail("data after the segment");

    Bytes buffer;
    while (at < segment_end) {
        check_stop();
        if (!file.header(at, id, size, head) || head > segment_end - at) return fail("unreadable data at offset " + std::to_string(at));
        const std::uint64_t data = at + head;
        if (id == kCluster) {
            if (tracks.empty()) return fail("clusters before the tracks");
            std::uint64_t end = 0;
            if (size == kUnknownSize) {
                if (!find_cluster_end(data, segment_end, end)) return false;
            } else {
                if (size > segment_end - data) return fail("element running past the segment");
                end = data + size;
            }
            if (end - data > kMaxElement) return fail("cluster too large");
            buffer.resize(static_cast<std::size_t>(end - data));
            if (!file.read(data, buffer.data(), buffer.size())) return fail("truncated file");
            if (!scan_cluster(buffer, sink)) return false;
            clusters.push_back({.position = at - segment_data, .data = data, .size = end - data});
            largest_cluster = std::max(largest_cluster, end - data);
            at = end;
            continue;
        }
        if (size == kUnknownSize || size > segment_end - data) return fail("element running past the segment");
        at = data + size;
        if (id == kVoid || id == kCrc32) continue;
        if (size > kMaxElement) return fail("element too large");
        Level1 element{.id = id, .data = Bytes(static_cast<std::size_t>(size))};
        if (!file.read(data, element.data.data(), element.data.size())) return fail("truncated file");
        if (id == kSeekHead) {
            seek_head = true;
            continue;
        }
        if (id == kCues) {
            cues_first = cues_first || clusters.empty();
            if (!read_cues(element)) return false;
            continue;
        }
        if (is_level1(id) && !well_formed(element.data.data(), element.data.size())) return fail("unreadable tracks, chapters, attachments or tags");
        if (id == kInfo || id == kTracks) {
            // old muxers write these again at the end, for recovery
            const auto first = std::ranges::find(elements, id, &Level1::id);
            if (first != elements.end()) {
                if (first->data != element.data) return fail("two different sets of tracks or information");
                continue;
            }
            if (id == kTracks && !read_tracks(element, select)) return false;
            if (id == kInfo) read_info(element);
        }
        elements.push_back(std::move(element));
    }
    if (tracks.empty()) return fail("no tracks");
    return zlib_frames_inflate() || fail("undecodable zlib frame");
}

/**
 * @brief Compresses the frames of zlib tracks again, and those of bitmap subtitles nobody compressed.
 */
void MkvRewriter::Impl::deflate_subtitles(const ProcessingOptions& options) {
    std::vector<std::pair<TrackState*, std::size_t>> jobs;
    for (auto& [number, t] : tracks) {
        if (t.packed_bytes > kMaxPacked || webm) t.packed.clear();
        for (std::size_t i = 0; i < t.packed.size(); ++i) jobs.emplace_back(&t, i);
    }
    run_parallel(jobs.size(), [&](const std::size_t i) {
        const auto& [t, index] = jobs[i];
        Bytes& frame = t->packed[index];
        if (!t->zlib) {
            frame = ZopfliCompressor::compress(frame, options.zopfli_iterations(frame.size()));
            return;
        }
        if (const auto plain = inflate_all(frame.data(), frame.size()); plain) {
            if (auto smaller = ZopfliCompressor::compress(*plain, options.zopfli_iterations(plain->size())); smaller.size() < frame.size()) frame = std::move(smaller);
        }
    });
}

void MkvRewriter::Impl::read_replacements() {
    for (auto& [number, t] : tracks) {
        if (!t.replacement) continue;
        t.source.open(t.replacement->file, std::ios::binary);
        t.common.reset();
        t.shortest = ~0ull;
        t.header.clear();
        Bytes frame;
        for (const std::uint32_t size : t.replacement->sizes) {
            frame.resize(size);
            t.source.read(reinterpret_cast<char*>(frame.data()), size);
            if (!t.source) throw std::runtime_error("can't read " + t.replacement->file.string());
            t.add_common(frame.data(), size);
        }
        t.source.seekg(0);
    }
}

bool MkvRewriter::Impl::put_tracks(Bytes& out, const Level1& element) {
    // how each track's frames are written
    for (auto& [number, t] : tracks) {
        t.new_header = t.header;
        if (webm) continue;
        if (!t.zlib && t.common) {
            Bytes header = *t.common;
            // a frame isn't left empty
            if (header.size() >= t.shortest) header.resize(static_cast<std::size_t>(std::max<std::uint64_t>(t.shortest, 1) - 1));
            if (header.size() > t.header.size()) t.new_header = std::move(header);
            // the declaration has to pay for itself
            if (t.header.empty() && t.new_header.size() * t.frames_out() <= header_removal(t.new_header).size()) t.new_header.clear();
        }
        if (t.zlib) t.new_zlib = true;
        else if (!t.packed.empty()) {
            std::uint64_t deflated = zlib_encoding().size();
            for (const auto& frame : t.packed) deflated += frame.size();
            const std::uint64_t plain = t.bytes - t.new_header.size() * t.frames + (t.new_header.empty() ? 0 : header_removal(t.new_header).size());
            t.new_zlib = deflated < plain;
            if (t.new_zlib) t.new_header.clear();
        }
        if (!t.new_zlib) t.packed.clear();
    }

    Bytes inner;
    const bool parsed = for_children(element.data.data(), element.data.size(), [&](const std::uint32_t id, const std::uint8_t* d, const std::size_t n) {
        if (id == kVoid || id == kCrc32) return true;
        if (id != kTrackEntry) {
            put_element(inner, id, d, n);
            return true;
        }
        std::uint64_t number = 0;
        Implied implied;
        for_children(d, n, [&](const std::uint32_t cid, const std::uint8_t* c, const std::size_t cn) {
            if (cid == kTrackNumber) number = unsigned_value(c, cn);
            else if (cid == kVideo) implied.read_video(c, cn);
            else if (cid == kAudio) implied.read_audio(c, cn);
            return true;
        });
        const TrackState& t = tracks.at(number);
        Bytes entry;
        const bool read = put_children(entry, d, n, [&](const std::uint32_t cid, const std::uint8_t* c, const std::size_t cn) {
            if (cid == kCodecPrivate && t.replacement) {
                put_element(entry, kCodecPrivate, t.replacement->codec_private);
                return true;
            }
            // no single duration fits frames of different lengths
            if (cid == kDefaultDuration && t.redivided()) return true;
            return cid == kContentEncodings || (cid == kCodecPrivate && cn == 0) || implied.covers(cid, c, cn);
        });
        const Bytes encodings = t.new_zlib ? zlib_encoding() : t.new_header.empty() ? Bytes{} : header_removal(t.new_header);
        put_bytes(entry, encodings.data(), encodings.size());
        put_element(inner, kTrackEntry, entry);
        return read;
    });
    put_element(out, kTracks, inner);
    return parsed || fail("unreadable tracks");
}

/**
 * @brief Writes the tags, with the size and bitrate mkvmerge notes there brought up to date for replaced tracks.
 */
void MkvRewriter::Impl::put_tags(Bytes& out, const Level1& element) {
    Bytes inner;
    const bool parsed = for_children(element.data.data(), element.data.size(), [&](const std::uint32_t id, const std::uint8_t* d, const std::size_t n) {
        if (id == kVoid || id == kCrc32) return true;
        const TrackState* track = nullptr;
        std::optional<std::uint64_t> duration;
        const auto simple = [](const std::uint8_t* p, const std::size_t len, std::string& name, std::string& value) {
            return for_children(p, len, [&](const std::uint32_t cid, const std::uint8_t* c, const std::size_t cn) {
                if (cid == kTagName) name = text_of(c, cn);
                else if (cid == kTagString) value = text_of(c, cn);
                return true;
            });
        };
        if (id == kTag) {
            for_children(d, n, [&](const std::uint32_t cid, const std::uint8_t* c, const std::size_t cn) {
                if (cid == kTargets) {
                    for_children(c, cn, [&](const std::uint32_t tid, const std::uint8_t* v, const std::size_t vn) {
                        if (tid != kTagTrackUid) return true;
                        const auto uid = unsigned_value(v, vn);
                        for (const auto& [number, t] : tracks) {
                            if (t.info.uid == uid && uid != 0 && t.replacement) track = &t;
                        }
                        return true;
                    });
                } else if (cid == kSimpleTag) {
                    std::string name, value;
                    if (simple(c, cn, name, value) && name.starts_with("DURATION")) duration = duration_of(value);
                }
                return true;
            });
        }
        if (id == kTag && track != nullptr) {
            std::uint64_t bytes = 0;
            for (const auto size : track->replacement->sizes) bytes += size;
            Bytes tag;
            // a tag can hold others, which aren't about the track's size
            const auto is_child = [](const std::uint8_t* p, const std::size_t len, const std::uint8_t* child) {
                bool found = false;
                for_children(p, len, [&](std::uint32_t, const std::uint8_t* q, std::size_t) {
                    found = found || q == child;
                    return true;
                });
                return found;
            };
            const auto renew = [&](const std::uint32_t cid, const std::uint8_t* c, const std::size_t cn) {
                if (cid != kSimpleTag || !is_child(d, n, c)) return false;
                std::string name, value;
                if (!simple(c, cn, name, value)) return false;
                std::string now;
                if ((name == "NUMBER_OF_BYTES" || name.starts_with("NUMBER_OF_BYTES-")) && value == std::to_string(track->bytes)) {
                    now = std::to_string(bytes);
                } else if ((name == "NUMBER_OF_FRAMES" || name.starts_with("NUMBER_OF_FRAMES-")) && value == std::to_string(track->frames)) {
                    now = std::to_string(track->frames_out());
                } else if ((name == "BPS" || name.starts_with("BPS-")) && duration && *duration >= 1000000) {
                    const auto rate = [&](const std::uint64_t b) { return std::to_string(b * 8 * 1000 / (*duration / 1000000)); };
                    if (value == rate(track->bytes)) now = rate(bytes);
                }
                if (now.empty()) return false;
                Bytes changed;
                put_children(changed, c, cn, [&](const std::uint32_t sid, const std::uint8_t* s, std::size_t) {
                    if (sid != kTagString || !is_child(c, cn, s)) return false;
                    put_element(changed, kTagString, reinterpret_cast<const std::uint8_t*>(now.data()), now.size());
                    return true;
                });
                put_element(tag, kSimpleTag, changed);
                return true;
            };
            if (put_children(tag, d, n, renew)) {
                put_element(inner, kTag, tag);
                return true;
            }
        }
        Bytes same;
        if (id == kTag && put_children(same, d, n)) put_element(inner, id, same);
        else put_element(inner, id, d, n);
        return true;
    });
    put_element(out, kTags, parsed ? inner : element.data);
}

/**
 * @brief Calls visit(place, data, size) for every attached file, in order.
 */
template <typename Visit>
void for_attached(const std::vector<Level1>& elements, Visit visit) {
    std::uint64_t place = 0;
    for (const auto& element : elements) {
        if (element.id != kAttachments) continue;
        for_children(element.data.data(), element.data.size(), [&](const std::uint32_t id, const std::uint8_t* d, const std::size_t n) {
            if (id == kAttachedFile) visit(place++, d, n);
            return true;
        });
    }
}

std::vector<std::uint64_t> MkvRewriter::Impl::matching_attachments(const std::uint64_t uid, const std::string& name, const std::string& media_type) const {
    std::vector<std::uint64_t> places;
    for_attached(elements, [&](const std::uint64_t place, const std::uint8_t* d, const std::size_t n) {
        std::uint64_t file_uid = 0;
        std::string file_name, type;
        for_children(d, n, [&](const std::uint32_t id, const std::uint8_t* c, const std::size_t cn) {
            if (id == kFileUid) file_uid = unsigned_value(c, cn);
            else if (id == kFileName) file_name = text_of(c, cn);
            else if (id == kFileMediaType) type = text_of(c, cn);
            return true;
        });
        if (file_uid == uid && file_name == name && type == media_type) places.push_back(place);
    });
    return places;
}

void MkvRewriter::Impl::put_attachments(Bytes& out, const Level1& element) {
    std::map<const std::uint8_t*, std::uint64_t> places;
    for_attached(elements, [&](const std::uint64_t place, const std::uint8_t* d, std::size_t) { places[d] = place; });
    Bytes inner;
    const bool parsed = for_children(element.data.data(), element.data.size(), [&](const std::uint32_t id, const std::uint8_t* d, const std::size_t n) {
        if (id != kAttachedFile) {
            if (id != kVoid && id != kCrc32) put_element(inner, id, d, n);
            return true;
        }
        const auto fresh = attachments.find(places.at(d));
        Bytes attached;
        const bool read = put_children(attached, d, n, [&](const std::uint32_t cid, const std::uint8_t*, std::size_t) {
            if (cid != kFileData || fresh == attachments.end()) return false;
            put_element(attached, kFileData, fresh->second);
            return true;
        });
        if (read) put_element(inner, kAttachedFile, attached);
        return read;
    });
    put_element(out, kAttachments, parsed ? inner : element.data);
}

void MkvRewriter::Impl::put_block(Bytes& out, const std::uint32_t id, const BlockView& block, Bytes& scratch) {
    TrackState& t = tracks.at(block.track);
    std::vector<std::pair<const std::uint8_t*, std::size_t>> frames = block.frames;
    if (t.replacement) {
        std::size_t total = 0;
        for (std::size_t i = 0; i < frames.size(); ++i) total += t.replacement->sizes[t.next + i];
        scratch.resize(total);
        t.source.read(reinterpret_cast<char*>(scratch.data()), static_cast<std::streamsize>(total));
        if (!t.source) throw std::runtime_error("can't read " + t.replacement->file.string());
        const std::uint8_t* p = scratch.data();
        for (auto& frame : frames) {
            const std::size_t size = t.replacement->sizes[t.next++];
            frame = {p + t.new_header.size(), size - t.new_header.size()};
            p += size;
        }
    } else if (t.new_zlib) {
        for (auto& frame : frames) {
            const Bytes& packed = t.packed[t.next++];
            frame = {packed.data(), packed.size()};
        }
    } else if (t.new_header.size() > t.header.size()) {
        const std::size_t more = t.new_header.size() - t.header.size();
        for (auto& [p, size] : frames) p += more, size -= more;
    }

    // the lace table that takes the fewest bytes: 1 xiph, 2 fixed, 3 ebml
    unsigned lacing = 0;
    Bytes lace;
    if (frames.size() > 1) {
        lace.push_back(static_cast<std::uint8_t>(frames.size() - 1));
        if (std::ranges::all_of(frames, [&](const auto& f) { return f.second == frames.front().second; })) {
            lacing = 2;
        } else {
            Bytes xiph, ebml_lace;
            put_vint(ebml_lace, frames.front().second);
            for (std::size_t i = 0; i + 1 < frames.size(); ++i) {
                const std::size_t size = frames[i].second;
                xiph.insert(xiph.end(), size / 255, 255);
                xiph.push_back(static_cast<std::uint8_t>(size % 255));
                if (i == 0) continue;
                const auto delta = static_cast<std::int64_t>(size) - static_cast<std::int64_t>(frames[i - 1].second);
                unsigned n = 1;
                while (delta <= -(1ll << (7 * n - 1)) || delta >= 1ll << (7 * n - 1)) ++n;
                put_vint(ebml_lace, static_cast<std::uint64_t>(delta + (1ll << (7 * n - 1)) - 1), n);
            }
            lacing = xiph.size() < ebml_lace.size() ? 1 : 3;
            const Bytes& table = lacing == 1 ? xiph : ebml_lace;
            put_bytes(lace, table.data(), table.size());
        }
    }

    std::size_t size = vint_length(block.track) + 3 + lace.size();
    for (const auto& frame : frames) size += frame.second;
    put_id(out, id);
    put_vint(out, size);
    put_vint(out, block.track);
    put_number(out, static_cast<std::uint16_t>(block.timestamp), 2);
    out.push_back(static_cast<std::uint8_t>((block.flags & ~0x06) | lacing << 1));
    put_bytes(out, lace.data(), lace.size());
    for (const auto& [p, n] : frames) put_bytes(out, p, n);
}

/**
 * @brief Writes a block for each new frame that starts in this one of the source: none when they started before it.
 * @details A cluster can be as long as the times of its blocks allow, and the last new frame start after that.
 */
bool MkvRewriter::Impl::put_redivided(Bytes& out, const std::uint32_t id, const BlockView& block, const std::uint64_t cluster, Bytes& scratch) {
    TrackState& t = tracks.at(block.track);
    const MkvTrackFrames& r = *t.replacement;
    const std::uint64_t first = t.passed * r.source_length;
    t.passed += block.frames.size();
    while (t.next < r.sizes.size() && t.next_start < t.passed * r.source_length) {
        const double late = static_cast<double>(t.next_start - first) * r.sample_time / static_cast<double>(scale);
        auto time = block.timestamp + static_cast<std::int64_t>(late + 0.5);
        // rounded times of very short frames could go back
        if (!t.placed.empty()) time = std::max(time, t.placed.back().time - cluster_time);
        const bool beyond = time > std::numeric_limits<std::int16_t>::max();
        Bytes& to = beyond ? extra : out;
        if (beyond && extra.empty()) {
            extra_time = cluster_time + time;
            put_uint(extra, kTimestamp, static_cast<std::uint64_t>(extra_time));
        }
        t.next_start += r.lengths[t.next];
        // no cluster of the source starts one byte after another
        t.placed.push_back({.time = cluster_time + time, .cluster = cluster + (beyond ? 1 : 0), .at = to.size()});
        if (beyond) time += cluster_time - extra_time;
        if (time != static_cast<std::int16_t>(time)) return fail("a new frame too far from its cluster");
        BlockView one{.track = block.track, .timestamp = static_cast<std::int16_t>(time), .flags = block.flags, .frames = {{nullptr, 0}}};
        if (id == kSimpleBlock) {
            put_block(to, id, one, scratch);
        } else {
            Bytes group;
            put_block(group, kBlock, one, scratch);
            put_element(to, id, group);
        }
    }
    return true;
}

bool MkvRewriter::Impl::put_cluster(Bytes& out, const Bytes& data, const std::uint64_t position,
                                    std::map<std::pair<std::uint64_t, std::uint64_t>, std::uint64_t>& blocks) {
    const std::uint8_t* start = data.data();
    Bytes scratch;
    const auto put_child = [&](const std::uint32_t id, const std::uint8_t* d, const std::size_t n) {
        if (id == kVoid || id == kCrc32 || id == kPosition || id == kPrevSize) return true;
        BlockView block;
        if (id == kTimestamp) {
            put_uint(out, id, unsigned_value(d, n));
            cluster_time = static_cast<std::int64_t>(unsigned_value(d, n));
        } else if (id == kSimpleBlock) {
            if (!split_block(d, n, block)) return false;
            if (tracks.at(block.track).redivided()) return put_redivided(out, id, block, position, scratch);
            put_block(out, id, block, scratch);
        } else if (id == kBlockGroup) {
            bool redivided = false;
            const bool found = for_children(d, n, [&](const std::uint32_t gid, const std::uint8_t* g, const std::size_t gn) {
                if (gid != kBlock) return true;
                if (!split_block(g, gn, block)) return false;
                redivided = tracks.at(block.track).redivided();
                return true;
            });
            if (!found) return false;
            if (redivided) return put_redivided(out, id, block, position, scratch);
            Bytes group;
            const bool read = for_children(d, n, [&](const std::uint32_t gid, const std::uint8_t* g, const std::size_t gn) {
                if (gid == kVoid || gid == kCrc32) return true;
                if (gid == kBlock) {
                    if (!split_block(g, gn, block)) return false;
                    put_block(group, gid, block, scratch);
                } else if (gid == kBlockDuration && gn <= 8) {
                    put_uint(group, gid, unsigned_value(g, gn));
                } else if ((gid == kReferenceBlock || gid == kDiscardPadding) && gn > 0 && gn <= 8) {
                    put_int(group, gid, signed_value(g, gn));
                } else if (gid == kReferencePriority && gn <= 8 && unsigned_value(g, gn) == 0) {
                    return true;
                } else if (gid == kSlices || (gid == kBlockAdditions && !webm)) {
                    // browsers may want the id of a WebM's alpha spelled out
                    Bytes inner;
                    if (!put_children(inner, g, gn)) return false;
                    put_element(group, gid, inner);
                } else {
                    put_element(group, gid, g, gn);
                }
                return true;
            });
            if (!read) return false;
            put_element(out, id, group);
        } else {
            put_element(out, id, d, n);
        }
        return true;
    };
    return for_children(data.data(), data.size(), [&](const std::uint32_t id, const std::uint8_t* d, const std::size_t n) {
        const std::size_t before = out.size();
        if (!put_child(id, d, n)) return false;
        // where the cues say this block is
        if (const auto wanted = blocks.find({position, static_cast<std::uint64_t>(start - data.data())});
            wanted != blocks.end() && (id == kSimpleBlock || id == kBlockGroup) && out.size() > before) {
            wanted->second = before;
        }
        start = d + n;
        return true;
    });
}

/// @brief Gives the tracks with frames of other lengths cues of their own, since their times change.
void MkvRewriter::Impl::split_redivided_cues() {
    std::vector<Cue> split;
    for (auto& cue : cues) {
        std::vector<CuePosition> others;
        for (auto& p : cue.positions) {
            if (tracks.at(p.track).redivided()) split.push_back({.time = cue.time, .positions = {std::move(p)}, .redivided = true});
            else others.push_back(std::move(p));
        }
        if (!others.empty()) split.push_back({.time = cue.time, .positions = std::move(others)});
    }
    cues = std::move(split);
}

/**
 * @brief Points those cues at the block that now holds what they pointed at, and gives them its time.
 * @param fixed Keeps the ones that end up equal, as the space for all of them is taken.
 */
void MkvRewriter::Impl::place_redivided_cues(const bool fixed) {
    for (auto& cue : cues) {
        if (!cue.redivided) continue;
        CuePosition& p = cue.positions.front();
        const std::vector<Placed>& placed = tracks.at(p.track).placed;
        auto to = std::ranges::upper_bound(placed, static_cast<std::int64_t>(cue.time), {}, &Placed::time);
        if (to != placed.begin()) --to;
        cue.time = static_cast<std::uint64_t>(to->time);
        p.cluster = to->cluster;
        if (p.block) p.block = to->at;
    }
    if (fixed) return;
    std::ranges::stable_sort(cues, {}, &Cue::time);
    std::set<std::pair<std::uint64_t, std::uint64_t>> seen;
    std::erase_if(cues, [&](const Cue& cue) { return cue.redivided && !seen.emplace(cue.positions.front().track, cue.time).second; });
}

bool MkvRewriter::Impl::write(const fs::path& output, const ProcessingOptions* options) {
    if (options != nullptr) {
        deflate_subtitles(*options);
    } else {
        for (auto& [number, t] : tracks) {
            if (!t.zlib) t.packed.clear();
        }
    }
    read_replacements();

    std::vector<std::pair<std::uint32_t, Bytes>> front;
    constexpr std::uint32_t kOrder[] = {kInfo, kTracks, kChapters, kAttachments, kTags};
    for (const std::uint32_t id : kOrder) {
        for (const auto& element : elements) {
            if (element.id != id) continue;
            Bytes out;
            if (id == kTracks) {
                if (!put_tracks(out, element)) return false;
            } else if (id == kTags) {
                put_tags(out, element);
            } else if (id == kAttachments && !attachments.empty()) {
                put_attachments(out, element);
            } else {
                Bytes inner;
                put_element(out, id, put_children(inner, element.data.data(), element.data.size()) ? inner : element.data);
            }
            front.emplace_back(id, std::move(out));
        }
    }
    for (const auto& element : elements) {
        if (std::ranges::find(kOrder, element.id) != std::end(kOrder)) continue;
        Bytes out;
        put_element(out, element.id, element.data);
        front.emplace_back(element.id, std::move(out));
    }

    // cues that point nowhere in the source are dropped
    std::map<std::uint64_t, std::uint64_t> moved;
    for (const auto& c : clusters) moved[c.position] = 0;
    std::map<std::pair<std::uint64_t, std::uint64_t>, std::uint64_t> blocks;
    for (auto& cue : cues) {
        std::erase_if(cue.positions, [&](const CuePosition& p) { return !moved.contains(p.cluster) || !tracks.contains(p.track); });
    }
    std::erase_if(cues, [](const Cue& cue) { return cue.positions.empty(); });
    split_redivided_cues();
    for (auto& cue : cues) {
        cue.time_length = uint_length(cue.time);
        for (const auto& p : cue.positions) {
            if (p.block && !cue.redivided) blocks[{p.cluster, *p.block}] = kUnknownSize;
        }
    }

    // at the front the cues are written before the clusters they point at, so their numbers have a fixed length
    const unsigned position_length = uint_length(file.size());
    const unsigned block_length = uint_length(largest_cluster);
    const auto put_cues = [&](Bytes& out, const bool fixed) {
        Bytes inner;
        for (const auto& cue : cues) {
            Bytes point;
            if (fixed && uint_length(cue.time) > cue.time_length) return fail("a cue doesn't fit");
            put_uint(point, kCueTimeId, cue.time, fixed ? cue.time_length : uint_length(cue.time));
            for (const auto& p : cue.positions) {
                Bytes position;
                put_uint(position, kCueTrack, p.track);
                const std::uint64_t cluster = moved.at(p.cluster);
                put_uint(position, kCueClusterPosition, cluster, fixed ? position_length : uint_length(cluster));
                if (p.block) {
                    const std::uint64_t block = cue.redivided ? *p.block : blocks.at({p.cluster, *p.block});
                    if (fixed && block == kUnknownSize) {
                        // as long as the position would be
                        put_element(position, kVoid, Bytes(block_length));
                    } else if (fixed) {
                        if (uint_length(block) > block_length) return fail("a cue doesn't fit");
                        put_uint(position, kCueRelativePosition, block, block_length);
                    } else if (block != kUnknownSize) {
                        put_uint(position, kCueRelativePosition, block);
                    }
                }
                put_bytes(position, p.rest.data(), p.rest.size());
                put_element(point, kCueTrackPositions, position);
            }
            put_element(inner, kCuePoint, point);
        }
        put_element(out, kCues, inner);
        return true;
    };
    Bytes cue_bytes;
    if (cues_first && !cues.empty() && !put_cues(cue_bytes, true)) return false;

    // the seek head lists what follows it, so its own length moves every position in it
    Bytes seek;
    std::uint64_t cues_at = 0;
    const auto put_seek_head = [&] {
        for (std::size_t length = seek.size();;) {
            Bytes inner;
            std::uint64_t at = length;
            std::set<std::uint32_t> listed;
            const auto entry = [&](const std::uint32_t id, const std::uint64_t position, const unsigned width) {
                Bytes name, one;
                put_id(name, id);
                put_element(one, kSeekId, name);
                put_uint(one, kSeekPosition, position, width);
                put_element(inner, kSeek, one);
            };
            for (const auto& [id, data] : front) {
                if (listed.insert(id).second) entry(id, at, uint_length(at));
                at += data.size();
            }
            if (!cues.empty()) entry(kCues, cues_first ? at : cues_at, cues_first ? uint_length(at) : position_length);
            seek.clear();
            put_element(seek, kSeekHead, inner);
            if (seek.size() == length) return;
            length = seek.size();
        }
    };
    if (seek_head) put_seek_head();

    std::ofstream out(output, std::ios::binary | std::ios::trunc);
    const auto save = [&](const Bytes& data) {
        out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        if (!out) throw std::runtime_error("can't write " + output.string());
    };
    Bytes start = ebml;
    put_id(start, kSegment);
    const std::uint64_t size_at = start.size();
    const unsigned size_length = vint_length(file.size());
    put_vint(start, 0, size_length);
    save(start);
    std::uint64_t at = 0;
    save(seek);
    at += seek.size();
    for (const auto& [id, data] : front) {
        save(data);
        at += data.size();
    }
    const std::uint64_t front_cues_at = at;
    save(cue_bytes);
    at += cue_bytes.size();

    Bytes buffer, cluster;
    for (const auto& c : clusters) {
        check_stop();
        buffer.resize(static_cast<std::size_t>(c.size));
        if (!file.read(c.data, buffer.data(), buffer.size())) return fail("truncated file");
        cluster.clear();
        if (!put_cluster(cluster, buffer, c.position, blocks)) return fail("unreadable cluster");
        for (const auto& [from, data] : {std::pair{c.position, &cluster}, std::pair{c.position + 1, &extra}}) {
            if (data == &extra && extra.empty()) continue;
            moved[from] = at;
            Bytes head;
            put_id(head, kCluster);
            put_vint(head, data->size());
            save(head);
            save(*data);
            at += head.size() + data->size();
        }
        extra.clear();
    }

    const std::size_t reserved = cue_bytes.size();
    if (!cues.empty()) {
        place_redivided_cues(cues_first);
        cue_bytes.clear();
        if (!put_cues(cue_bytes, cues_first)) return false;
        if (!cues_first) {
            cues_at = at;
            save(cue_bytes);
            at += cue_bytes.size();
            const std::size_t length = seek.size();
            if (seek_head) put_seek_head();
            if (seek.size() != length) return fail("the seek head changed length");
        } else if (cue_bytes.size() != reserved) {
            return fail("the cues changed length");
        }
    }
    if (vint_length(at) > size_length) return fail("the result is larger than the source");
    Bytes size;
    put_vint(size, at, size_length);
    out.seekp(static_cast<std::streamoff>(size_at));
    save(size);
    save(seek);
    if (cues_first && !cues.empty()) {
        out.seekp(static_cast<std::streamoff>(start.size() + front_cues_at));
        save(cue_bytes);
    }
    out.close();
    if (!out) throw std::runtime_error("can't write " + output.string());
    return true;
}

MkvRewriter::MkvRewriter(std::filesystem::path input) : impl_(std::make_unique<Impl>(std::move(input))) {}
MkvRewriter::~MkvRewriter() = default;

bool MkvRewriter::scan(const Select& select, const FrameSink& sink) { return impl_->scan(select, sink); }

bool MkvRewriter::can_redivide(const std::uint64_t track) const { return impl_->can_redivide(track); }

void MkvRewriter::replace_track(MkvTrackFrames frames) {
    TrackState& t = impl_->tracks.at(frames.number);
    if (t.zlib || (frames.lengths.empty() && frames.sizes.size() != t.frames)) throw std::runtime_error("a track can only get as many frames as it has");
    if (!frames.lengths.empty()) {
        // every one of them has to start in a frame of the source
        const std::uint64_t samples = std::accumulate(frames.lengths.begin(), frames.lengths.end(), std::uint64_t{0});
        const std::uint64_t whole = t.frames * frames.source_length;
        if (frames.lengths.size() != frames.sizes.size() || samples > whole || samples + frames.source_length <= whole) {
            throw std::runtime_error("new frames of a track don't last as long as its own");
        }
    }
    t.replacement = std::move(frames);
}

bool MkvRewriter::replace_attachment(const std::uint64_t uid, const std::string& name, const std::string& media_type, std::vector<std::uint8_t> data) {
    const auto places = impl_->matching_attachments(uid, name, media_type);
    if (places.size() != 1) return false;
    impl_->attachments[places.front()] = std::move(data);
    return true;
}

bool MkvRewriter::write(const std::filesystem::path& output, const ProcessingOptions* options) { return impl_->write(output, options); }

const std::string& MkvRewriter::problem() const noexcept { return impl_->problem; }

} // namespace chisel
