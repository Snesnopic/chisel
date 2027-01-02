//
// Created by Giuseppe Francione on 01/01/27.
//

#include "sevenzip_format.hpp"
#include "lzma_search.hpp"
#include "../../include/file_utils.hpp"
#include "../../include/thread_pool.hpp"
#include <libdeflate.h>
#include <algorithm>
#include <cstring>
#include <fstream>
#include <functional>
#include <numeric>
#include <span>
#include <stdexcept>
#include <string_view>

namespace chisel::sevenzip {

static constexpr std::string_view kSignature("7z\xBC\xAF\x27\x1C", 6);
// what a header may unpack to: a damaged one asks for more than there is memory
static constexpr std::uint64_t kMaxHeader = 512ull << 20;

enum Id : std::uint64_t {
    kEnd = 0x00, kHeader = 0x01, kArchiveProperties = 0x02, kMainStreams = 0x04, kFiles = 0x05, kPackInfo = 0x06,
    kUnpackInfo = 0x07, kSubStreams = 0x08, kSize = 0x09, kCrc = 0x0A, kFolder = 0x0B, kUnpackSizes = 0x0C,
    kStreamCounts = 0x0D, kEmptyStream = 0x0E, kNames = 0x11, kAttributes = 0x15, kEncodedHeader = 0x17
};

// what the caller reports: the archive stays as it is
class Refused final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

std::uint64_t Block::size() const {
    for (std::size_t out = 0; out < sizes.size(); ++out) {
        if (std::ranges::none_of(bindings, [out](const auto& b) { return b.second == out; })) return sizes[out];
    }
    return 0;
}

std::uint64_t Block::pack_size() const { return std::accumulate(pack_sizes.begin(), pack_sizes.end(), std::uint64_t{0}); }

static std::uint64_t lzma2_dictionary(const std::uint8_t p) { return p >= 40 ? 0xFFFFFFFFull : (2ull | (p & 1)) << (p / 2 + 11); }

std::uint64_t Block::dictionary() const {
    std::uint64_t largest = 0;
    for (const Coder& c : coders) {
        if (c.method == kLzma2 && c.properties.size() == 1) largest = std::max(largest, lzma2_dictionary(c.properties[0]));
        if (c.method == kLzma && c.properties.size() == 5) largest = std::max<std::uint64_t>(largest, read_le32(&c.properties[1]));
    }
    return largest;
}

namespace {

class Cursor {
public:
    explicit Cursor(const std::span<const std::uint8_t> data) : data_(data) {}

    std::span<const std::uint8_t> take(const std::uint64_t n) {
        if (n > left()) throw Refused("its header ends early");
        const auto got = data_.subspan(at_, static_cast<std::size_t>(n));
        at_ += static_cast<std::size_t>(n);
        return got;
    }
    std::uint8_t byte() { return take(1)[0]; }

    // the first byte's leading ones tell how many bytes follow, its other bits are the highest
    std::uint64_t number() {
        const std::uint8_t first = byte();
        std::uint64_t value = 0;
        for (int i = 0; i < 8; ++i) {
            const int mask = 0x80 >> i;
            if ((first & mask) == 0) return value | static_cast<std::uint64_t>(first & (mask - 1)) << (8 * i);
            value |= static_cast<std::uint64_t>(byte()) << (8 * i);
        }
        return value;
    }
    // of things that take at least a bit each in what is left
    std::size_t count() {
        const std::uint64_t n = number();
        if (n > data_.size() * 8ull) throw Refused("its header counts more than it can hold");
        return static_cast<std::size_t>(n);
    }
    std::vector<bool> bits(const std::size_t n) {
        const auto packed = take((static_cast<std::uint64_t>(n) + 7) / 8);
        std::vector<bool> out(n);
        for (std::size_t i = 0; i < n; ++i) out[i] = (packed[i / 8] & 0x80 >> i % 8) != 0;
        return out;
    }
    std::vector<bool> all_or_bits(const std::size_t n) { return byte() != 0 ? std::vector<bool>(n, true) : bits(n); }
    std::vector<std::optional<std::uint32_t>> digests(const std::size_t n) {
        const auto known = all_or_bits(n);
        std::vector<std::optional<std::uint32_t>> out(n);
        for (std::size_t i = 0; i < n; ++i) {
            if (known[i]) out[i] = read_le32(take(4).data());
        }
        return out;
    }
    void expect(const std::uint64_t id) {
        if (number() != id) throw Refused("its header has parts in an order chisel doesn't know");
    }
    [[nodiscard]] std::size_t at() const { return at_; }
    [[nodiscard]] std::uint64_t left() const { return data_.size() - at_; }

private:
    std::span<const std::uint8_t> data_;
    std::size_t at_ = 0;
};

Block read_block(Cursor& c) {
    Block block;
    const std::size_t coders = c.count();
    if (coders == 0 || coders > 32) throw Refused("a block has no coders, or too many");
    std::uint64_t inputs = 0, outputs = 0;
    for (std::size_t i = 0; i < coders; ++i) {
        const std::uint8_t flags = c.byte();
        if (flags & 0xC0) throw Refused("a block has a coder of a later version");
        Coder coder;
        const auto method = c.take(flags & 0x0F);
        coder.method.assign(method.begin(), method.end());
        if (flags & 0x10) {
            coder.inputs = c.number();
            coder.outputs = c.number();
        }
        if (coder.inputs > 32 || coder.outputs != 1) throw Refused("a block has a coder with odd streams");
        if (flags & 0x20) {
            const auto properties = c.take(c.number());
            coder.properties.assign(properties.begin(), properties.end());
        }
        inputs += coder.inputs;
        outputs += coder.outputs;
        block.coders.push_back(std::move(coder));
    }
    if (inputs < outputs) throw Refused("a block has a coder with odd streams");
    for (std::uint64_t i = 1; i < outputs; ++i) {
        const std::uint64_t in = c.number(), out = c.number();
        if (in >= inputs || out >= outputs) throw Refused("a block ties streams that don't exist");
        block.bindings.emplace_back(in, out);
    }
    const std::uint64_t packed = inputs - block.bindings.size();
    if (packed == 1) {
        for (std::uint64_t in = 0; in < inputs; ++in) {
            if (std::ranges::none_of(block.bindings, [in](const auto& b) { return b.first == in; })) block.packed.push_back(in);
        }
    } else {
        for (std::uint64_t i = 0; i < packed; ++i) block.packed.push_back(c.number());
    }
    // every input comes from one place, and every output but the last one goes to one
    std::vector<std::uint64_t> used = block.packed, tied;
    for (const auto& [in, out] : block.bindings) {
        used.push_back(in);
        tied.push_back(out);
    }
    std::ranges::sort(used);
    std::ranges::sort(tied);
    if (used.size() != inputs || used.back() >= inputs || std::ranges::adjacent_find(used) != used.end() ||
        std::ranges::adjacent_find(tied) != tied.end()) {
        throw Refused("a block ties streams twice");
    }
    return block;
}

// the blocks and the content of their files, as a whole archive or an encoded header lists them
void read_streams(Cursor& c, const std::uint64_t packed_end, std::vector<Block>& blocks, std::vector<Stream>& streams) {
    std::uint64_t id = c.number();
    std::uint64_t pack_at = 0;
    std::vector<std::uint64_t> pack_sizes;
    if (id == kPackInfo) {
        pack_at = c.number();
        const std::size_t n = c.count();
        id = c.number();
        if (id == kSize) {
            for (std::size_t i = 0; i < n; ++i) pack_sizes.push_back(c.number());
            id = c.number();
        }
        if (id == kCrc) {
            c.digests(n);
            id = c.number();
        }
        if (id != kEnd || pack_sizes.size() != n) throw Refused("its packed streams have no sizes");
        id = c.number();
    }
    if (id == kUnpackInfo) {
        c.expect(kFolder);
        const std::size_t n = c.count();
        if (c.byte() != 0) throw Refused("its blocks are described elsewhere");
        for (std::size_t i = 0; i < n; ++i) blocks.push_back(read_block(c));
        c.expect(kUnpackSizes);
        for (Block& block : blocks) {
            for (std::size_t i = 0; i < block.coders.size(); ++i) block.sizes.push_back(c.number());
        }
        id = c.number();
    }
    std::vector<std::optional<std::uint32_t>> block_crcs(blocks.size());
    if (!blocks.empty()) {
        if (id == kCrc) {
            block_crcs = c.digests(blocks.size());
            id = c.number();
        }
        if (id != kEnd) throw Refused("its header has parts in an order chisel doesn't know");
        id = c.number();
    }
    for (Block& block : blocks) block.files = 1;
    const bool listed = id == kSubStreams;
    if (listed) id = c.number();
    if (listed && id == kStreamCounts) {
        for (Block& block : blocks) block.files = c.count();
        id = c.number();
    }
    const bool sized = listed && id == kSize;
    for (const Block& block : blocks) {
        std::uint64_t left = block.size();
        if (block.files > 1 && !sized) throw Refused("its files have no sizes");
        for (std::size_t i = 0; i < block.files; ++i) {
            const std::uint64_t size = i + 1 < block.files ? c.number() : left;
            if (size > left) throw Refused("a block is smaller than its files");
            left -= size;
            streams.push_back({.size=size, .crc=std::nullopt});
        }
    }
    if (sized) id = c.number();
    std::vector<Stream*> unknown;
    std::size_t stream = 0;
    for (std::size_t i = 0; i < blocks.size(); ++i) {
        if (blocks[i].files == 1 && block_crcs[i]) {
            streams[stream++].crc = block_crcs[i];
        } else {
            for (std::size_t k = 0; k < blocks[i].files; ++k) unknown.push_back(&streams[stream++]);
        }
    }
    if (listed && id == kCrc) {
        const auto crcs = c.digests(unknown.size());
        for (std::size_t i = 0; i < unknown.size(); ++i) unknown[i]->crc = crcs[i];
        id = c.number();
    }
    if (listed) {
        if (id != kEnd) throw Refused("its header has parts in an order chisel doesn't know");
        id = c.number();
    }
    if (id != kEnd) throw Refused("its header has parts in an order chisel doesn't know");

    std::size_t pack = 0;
    for (Block& block : blocks) {
        block.pack_at = kStart + pack_at;
        for (std::size_t i = 0; i < block.packed.size(); ++i) {
            if (pack == pack_sizes.size()) throw Refused("its blocks have no packed data");
            const std::uint64_t size = pack_sizes[pack++];
            if (size > packed_end || pack_at > packed_end - size) throw Refused("its packed data is cut short");
            block.pack_sizes.push_back(size);
            pack_at += size;
        }
    }
    if (pack != pack_sizes.size()) throw Refused("it has packed data of no block");
}

Bytes read_bytes(std::ifstream& in, const std::uint64_t at, const std::uint64_t n) {
    Bytes out(static_cast<std::size_t>(n));
    in.clear();
    in.seekg(static_cast<std::streamoff>(at));
    in.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(n));
    if (static_cast<std::uint64_t>(in.gcount()) != n) throw Refused("it ends early");
    return out;
}

Bytes decode_header(std::ifstream& in, const Block& block, const Stream& stream) {
    if (block.coders.size() != 1 || stream.size > kMaxHeader) throw Refused("its header is encrypted or uses a method chisel doesn't know");
    const Bytes packed = read_bytes(in, block.pack_at, block.pack_size());
    const Coder& coder = block.coders[0];
    Bytes out(static_cast<std::size_t>(stream.size));
    if (coder.method == kCopy) {
        out = packed;
    } else {
        lzma_options_lzma options{};
        if (coder.method == kLzma2 && coder.properties.size() == 1) {
            options.dict_size = static_cast<std::uint32_t>(lzma2_dictionary(coder.properties[0]));
        } else if (coder.method == kLzma && coder.properties.size() == 5) {
            const std::uint8_t p = coder.properties[0];
            set_model(options, {.lc=p % 9u, .lp=p / 9u % 5u, .pb=p / 45u});
            options.dict_size = read_le32(&coder.properties[1]);
            options.ext_flags = LZMA_LZMA1EXT_ALLOW_EOPM;
            lzma_set_ext_size(options, stream.size);
        } else {
            throw Refused("its header is encrypted or uses a method chisel doesn't know");
        }
        // nothing lies further back than the whole header
        options.dict_size = static_cast<std::uint32_t>(std::clamp<std::uint64_t>(stream.size, LZMA_DICT_SIZE_MIN, std::max<std::uint64_t>(options.dict_size, LZMA_DICT_SIZE_MIN)));
        const lzma_filter chain[] = {{coder.method == kLzma2 ? LZMA_FILTER_LZMA2 : LZMA_FILTER_LZMA1EXT, &options}, {LZMA_VLI_UNKNOWN, nullptr}};
        std::size_t in_at = 0, out_at = 0;
        if (lzma_raw_buffer_decode(chain, nullptr, packed.data(), &in_at, packed.size(), out.data(), &out_at, out.size()) != LZMA_OK ||
            out_at != out.size()) {
            throw Refused("its header is damaged");
        }
    }
    if (out.size() != stream.size || (stream.crc && libdeflate_crc32(0, out.data(), out.size()) != *stream.crc)) {
        throw Refused("its header is damaged");
    }
    return out;
}

void append_utf8(std::string& out, const std::uint32_t code) {
    if (code < 0x80) {
        out += static_cast<char>(code);
    } else if (code < 0x800) {
        out += {static_cast<char>(0xC0 | code >> 6), static_cast<char>(0x80 | (code & 0x3F))};
    } else if (code < 0x10000) {
        out += {static_cast<char>(0xE0 | code >> 12), static_cast<char>(0x80 | (code >> 6 & 0x3F)), static_cast<char>(0x80 | (code & 0x3F))};
    } else {
        out += {static_cast<char>(0xF0 | code >> 18), static_cast<char>(0x80 | (code >> 12 & 0x3F)),
                static_cast<char>(0x80 | (code >> 6 & 0x3F)), static_cast<char>(0x80 | (code & 0x3F))};
    }
}

std::string read_name(Cursor& c) {
    std::string name;
    for (std::uint32_t high = 0;;) {
        const std::uint32_t unit = read_le16(c.take(2).data());
        if (high != 0 && unit >= 0xDC00 && unit < 0xE000) {
            append_utf8(name, 0x10000 + ((high - 0xD800) << 10) + (unit - 0xDC00));
            high = 0;
            continue;
        }
        if (high != 0) append_utf8(name, high);
        high = unit >= 0xD800 && unit < 0xDC00 ? unit : 0;
        if (high != 0) continue;
        if (unit == 0) return name;
        append_utf8(name, unit);
    }
}

void read_files(Cursor& c, std::vector<FileInfo>& files) {
    files.resize(c.count());
    for (std::uint64_t id = c.number(); id != kEnd; id = c.number()) {
        Cursor part(c.take(c.number()));
        if (id == kEmptyStream) {
            const auto empty = part.bits(files.size());
            for (std::size_t i = 0; i < files.size(); ++i) files[i].has_stream = !empty[i];
        } else if (id == kNames || id == kAttributes) {
            const auto known = id == kAttributes ? part.all_or_bits(files.size()) : std::vector<bool>{};
            if (part.byte() != 0) throw Refused("its names or attributes are described elsewhere");
            for (std::size_t i = 0; i < files.size(); ++i) {
                if (id == kNames) files[i].name = read_name(part);
                else if (known[i]) files[i].attributes = read_le32(part.take(4).data());
            }
        }
    }
}

Header read_all(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary | std::ios::ate);
    if (!in) throw Refused("it can't be read");
    const auto size = static_cast<std::uint64_t>(in.tellg());
    if (size < kStart) throw Refused("it ends early");
    const Bytes start = read_bytes(in, 0, kStart);
    if (std::memcmp(start.data(), kSignature.data(), kSignature.size()) != 0 ||
        libdeflate_crc32(0, &start[12], 20) != read_le32(&start[8])) {
        throw Refused("its first bytes are damaged");
    }
    Header header;
    header.version = {start[6], start[7]};
    const std::uint64_t at = read_le64(&start[12]), length = read_le64(&start[20]);
    if (length == 0) throw Refused("it's empty");
    if (at > size - kStart || length > size - kStart - at || length > kMaxHeader) throw Refused("it ends early");
    if (kStart + at + length != size) throw Refused("something follows it");
    Bytes raw = read_bytes(in, kStart + at, length);
    if (libdeflate_crc32(0, raw.data(), raw.size()) != read_le32(&start[28])) throw Refused("its header is damaged");

    for (int depth = 0; raw[0] == kEncodedHeader; ++depth) {
        Cursor c{std::span<const std::uint8_t>{raw}.subspan(1)};
        std::vector<Block> blocks;
        std::vector<Stream> streams;
        read_streams(c, at, blocks, streams);
        if (depth == 4 || blocks.size() != 1 || streams.size() != 1 || streams[0].size == 0) throw Refused("its header is damaged");
        raw = decode_header(in, blocks[0], streams[0]);
    }
    Cursor c(raw);
    c.expect(kHeader);
    std::size_t part = c.at();
    std::uint64_t id = c.number();
    if (id == kArchiveProperties) {
        while (c.number() != kEnd) c.take(c.number());
        header.before.assign(raw.begin() + static_cast<std::ptrdiff_t>(part), raw.begin() + static_cast<std::ptrdiff_t>(c.at()));
        id = c.number();
    }
    if (id == kMainStreams) {
        read_streams(c, at, header.blocks, header.streams);
        part = c.at();
        id = c.number();
    }
    if (id != kFiles) throw Refused("it has no files, or a header with parts chisel doesn't know");
    read_files(c, header.files);
    header.section.assign(raw.begin() + static_cast<std::ptrdiff_t>(part), raw.begin() + static_cast<std::ptrdiff_t>(c.at()));
    c.expect(kEnd);
    if (c.left() != 0) throw Refused("its header has parts chisel doesn't know");
    const auto with_stream = std::ranges::count_if(header.files, [](const FileInfo& f) { return f.has_stream; });
    if (static_cast<std::size_t>(with_stream) != header.streams.size()) throw Refused("its files don't match its blocks");
    return header;
}

// --- writing ---

void put(Bytes& out, const std::span<const std::uint8_t> bytes) { out.insert(out.end(), bytes.begin(), bytes.end()); }

void put_number(Bytes& out, const std::uint64_t value) {
    int extra = 0;
    while (extra < 8 && value >> (7 * (extra + 1)) != 0) ++extra;
    const auto high = extra < 8 ? static_cast<std::uint8_t>(value >> (8 * extra)) : std::uint8_t{0};
    out.push_back(static_cast<std::uint8_t>(0xFF00 >> extra | high));
    for (int i = 0; i < extra; ++i) out.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
}

void put_crc(Bytes& out, const std::uint32_t crc) {
    out.resize(out.size() + 4);
    write_le32(&out[out.size() - 4], crc);
}

void put_streams(Bytes& out, const std::uint64_t pack_at, const std::vector<Block>& blocks, const std::vector<Stream>& streams) {
    put_number(out, kPackInfo);
    put_number(out, pack_at);
    put_number(out, std::accumulate(blocks.begin(), blocks.end(), std::uint64_t{0},
                                    [](const std::uint64_t n, const Block& b) { return n + b.pack_sizes.size(); }));
    put_number(out, kSize);
    for (const Block& block : blocks) {
        for (const std::uint64_t size : block.pack_sizes) put_number(out, size);
    }
    put_number(out, kEnd);

    put_number(out, kUnpackInfo);
    put_number(out, kFolder);
    put_number(out, blocks.size());
    out.push_back(0);
    for (const Block& block : blocks) {
        put_number(out, block.coders.size());
        for (const Coder& coder : block.coders) {
            const bool complex = coder.inputs != 1 || coder.outputs != 1;
            out.push_back(static_cast<std::uint8_t>(coder.method.size() | (complex ? 0x10 : 0) | (coder.properties.empty() ? 0 : 0x20)));
            put(out, coder.method);
            if (complex) {
                put_number(out, coder.inputs);
                put_number(out, coder.outputs);
            }
            if (coder.properties.empty()) continue;
            put_number(out, coder.properties.size());
            put(out, coder.properties);
        }
        for (const auto& [input, output] : block.bindings) {
            put_number(out, input);
            put_number(out, output);
        }
        if (block.packed.size() == 1) continue;
        for (const std::uint64_t input : block.packed) put_number(out, input);
    }
    put_number(out, kUnpackSizes);
    for (const Block& block : blocks) {
        for (const std::uint64_t size : block.sizes) put_number(out, size);
    }
    put_number(out, kEnd);

    put_number(out, kSubStreams);
    if (std::ranges::any_of(blocks, [](const Block& b) { return b.files != 1; })) {
        put_number(out, kStreamCounts);
        for (const Block& block : blocks) put_number(out, block.files);
    }
    if (std::ranges::any_of(blocks, [](const Block& b) { return b.files > 1; })) {
        put_number(out, kSize);
        std::size_t stream = 0;
        for (const Block& block : blocks) {
            for (std::size_t i = 0; i < block.files; ++i, ++stream) {
                if (i + 1 < block.files) put_number(out, streams[stream].size);
            }
        }
    }
    put_number(out, kCrc);
    out.push_back(1);
    for (const Stream& stream : streams) put_crc(out, stream.crc.value_or(0));
    put_number(out, kEnd);
    put_number(out, kEnd);
}

std::pair<Coder, Bytes> pack_header(const Bytes& raw) {
    // on so little data the model weighs more than trials can tell, and all of them take no time
    constexpr std::size_t kLittle = 256 << 10;
    std::vector<Model> models;
    for (Model m{.lc=0, .lp=0, .pb=0}; raw.size() <= kLittle && m.pb <= LZMA_PB_MAX; ++m.pb) {
        for (m.lp = 0; m.lp <= LZMA_LCLP_MAX; ++m.lp) {
            for (m.lc = 0; m.valid(); ++m.lc) models.push_back(m);
        }
        m.lc = m.lp = 0;
    }
    if (models.empty()) models.push_back(Trials(raw).best_model({}));
    std::vector<std::pair<Coder, Bytes>> packed(models.size());
    run_parallel(models.size(), [&](const std::size_t i) {
        lzma_options_lzma options{};
        if (lzma_lzma_preset(&options, 9 | LZMA_PRESET_EXTREME)) throw std::runtime_error("unsupported lzma preset");
        set_model(options, models[i]);
        options.dict_size = static_cast<std::uint32_t>(std::clamp<std::uint64_t>(raw.size(), LZMA_DICT_SIZE_MIN, options.dict_size));
        lzma_set_ext_size(options, raw.size());
        const lzma_filter chain[] = {{LZMA_FILTER_LZMA1EXT, &options}, {LZMA_VLI_UNKNOWN, nullptr}};
        packed[i].first = {.method=kLzma, .properties=Bytes(5)};
        lzma_stream stream = LZMA_STREAM_INIT;
        if (lzma_properties_encode(chain, packed[i].first.properties.data()) != LZMA_OK || lzma_raw_encoder(&stream, chain) != LZMA_OK) {
            throw std::runtime_error("failed to init lzma encoder");
        }
        packed[i].second = drain(stream, raw);
    });
    return std::move(*std::ranges::min_element(packed, {}, [](const auto& p) { return p.second.size(); }));
}

} // namespace

std::optional<Header> read_header(const std::filesystem::path& file, std::string& why) {
    try {
        return read_all(file);
    } catch (const Refused& e) {
        why = e.what();
        return std::nullopt;
    }
}

std::pair<Bytes, Bytes> write_header(const Header& header, const std::uint64_t packed) {
    Bytes raw{kHeader};
    put(raw, header.before);
    put_number(raw, kMainStreams);
    put_streams(raw, 0, header.blocks, header.streams);
    put(raw, header.section);
    put_number(raw, kEnd);

    auto [coder, body] = pack_header(raw);
    Bytes encoded{kEncodedHeader};
    put_streams(encoded, packed, {Block{.coders={coder}, .bindings={}, .packed={0}, .sizes={raw.size()}, .pack_sizes={body.size()}, .files=1}},
                {Stream{.size=raw.size(), .crc=libdeflate_crc32(0, raw.data(), raw.size())}});

    Bytes end;
    std::uint64_t at = packed;
    if (body.size() + encoded.size() < raw.size()) {
        at += body.size();
        end = std::move(body);
        raw = std::move(encoded);
    }
    Bytes start(kStart);
    std::ranges::copy(kSignature, start.begin());
    start[6] = header.version[0];
    start[7] = header.version[1];
    write_le64(&start[12], at);
    write_le64(&start[20], raw.size());
    write_le32(&start[28], libdeflate_crc32(0, raw.data(), raw.size()));
    write_le32(&start[8], libdeflate_crc32(0, &start[12], 20));
    put(end, raw);
    return {std::move(end), std::move(start)};
}

} // namespace chisel::sevenzip
