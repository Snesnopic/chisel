//
// Created by Giuseppe Francione on 26/03/26.
//

#include "../../include/swf_processor.hpp"
#include "../../include/mpeg_processor.hpp"
#include "../../include/thread_pool.hpp"
#include "../../include/logger.hpp"
#include "../../include/file_type.hpp"
#include "../../include/file_utils.hpp"
#include "../../include/random_utils.hpp"
#include "../utils/stream_search.hpp"
#include "file_utils.hpp"
#include <algorithm>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace chisel {

namespace swf {
namespace {

using Bytes = std::vector<uint8_t>;
using View = std::span<const uint8_t>;

constexpr std::size_t kHeader = 8;
constexpr std::size_t kLzmaHeader = 12;    // ZWS also has the size of its stream

// tag codes with a file or a zlib stream inside
enum Code : unsigned {
    kEnd = 0, kBits = 6, kJpegTables = 8, kSound = 14, kLossless = 20, kJpeg2 = 21, kJpeg3 = 35, kLossless2 = 36, kBinary = 87, kJpeg4 = 90
};

/// @brief One record of the movie: its bytes are where the body holds them.
struct Tag {
    unsigned code = 0;
    bool long_form = false;      ///< its size takes four bytes of its own, even when it would fit
    std::size_t at = 0;          ///< of its data
    std::size_t size = 0;
};

/// @brief What a tag holds: a file at @ref file, and a zlib stream from @ref zlib on.
struct Parts {
    std::size_t file = 0, file_size = 0;
    std::size_t zlib = 0, zlib_size = 0;
    bool length_first = false;    ///< the size of the file is written at offset 2
};

struct Movie {
    char kind = 0;               ///< F as it is, C with zlib, Z with LZMA
    uint8_t version = 0;
    Bytes body{};                ///< everything after the eight bytes of the header, decompressed
    std::vector<Tag> tags{};     ///< empty when they can't be followed to the last
    std::size_t end = 0;         ///< where the last tag ends
    uint32_t dictionary = 0;     ///< of the LZMA stream
    bool end_marker = false;
};

struct Damaged : std::runtime_error {
    using std::runtime_error::runtime_error;
};

uint32_t le16(const uint8_t* p) { return p[0] | uint32_t{p[1]} << 8; }

// the content of a zlib stream whose size isn't written anywhere, up to 1 GB
bool inflate(const View packed, Bytes& out) {
    const std::size_t most = std::min<std::size_t>(packed.size() * 1032 + 64, std::size_t{1} << 30);
    for (std::size_t limit = packed.size() * 4 + 1024;; limit *= 4) {
        if (decode_zlib_stream(packed, std::min(limit, most), out)) return true;
        if (limit >= most) return false;
    }
}

void find_tags(Movie& m) {
    const View b = m.body;
    if (b.empty()) return;
    // the frame's rectangle, its rate and the number of frames
    std::size_t pos = (5 + std::size_t{4} * (b[0] >> 3) + 7) / 8 + 4;
    std::vector<Tag> tags;
    while (pos + 2 <= b.size()) {
        const uint32_t head = le16(&b[pos]);
        Tag t{.code = head >> 6, .long_form = (head & 63) == 63, .at = pos + 2, .size = head & 63};
        if (t.long_form) {
            if (b.size() - t.at < 4) return;
            t.size = read_le32(&b[t.at]);
            t.at += 4;
        }
        if (t.size > b.size() - t.at) return;
        pos = t.at + t.size;
        tags.push_back(t);
        if (t.code != kEnd) continue;
        break;
    }
    // some movies end without the tag that says so
    if (tags.empty() || (tags.back().code != kEnd && pos != b.size())) return;
    m.end = pos;
    m.tags = std::move(tags);
}

Movie read_movie(const View data) {
    if (data.size() <= kHeader || data[1] != 'W' || data[2] != 'S') throw Damaged("not a Flash movie");
    Movie m{.kind = static_cast<char>(data[0]), .version = data[3]};
    const std::size_t size = read_le32(&data[4]);
    if (size <= kHeader) throw Damaged("its size is wrong");
    const std::size_t expected = size - kHeader;
    if (m.kind == 'F') {
        m.body.assign(data.begin() + kHeader, data.end());
    } else if (m.kind == 'C') {
        if (!decode_zlib_stream(data.subspan(kHeader), expected, m.body)) throw Damaged("its zlib stream is damaged");
    } else if (m.kind == 'Z') {
        if (data.size() < kLzmaHeader + 5 || data.size() - kLzmaHeader - 5 != read_le32(&data[kHeader])) throw Damaged("its size is wrong");
        auto body = decode_lzma_stream(data.subspan(kLzmaHeader), expected, m.end_marker);
        if (!body) throw Damaged("its LZMA stream is damaged");
        m.body = std::move(*body);
        m.dictionary = read_le32(&data[kLzmaHeader + 1]);
    } else {
        throw Damaged("not a Flash movie");
    }
    if (m.body.size() != expected) throw Damaged("its size is wrong");
    find_tags(m);
    return m;
}

std::optional<Parts> parts_of(const View d, const unsigned code) {
    switch (code) {
        case kBits:
        case kJpeg2:
            if (d.size() <= 2) return std::nullopt;
            return Parts{.file = 2, .file_size = d.size() - 2};
        case kJpeg3:
        case kJpeg4: {
            const std::size_t start = code == kJpeg3 ? 6 : 8;
            if (d.size() <= start) return std::nullopt;
            const std::size_t size = read_le32(&d[2]);
            if (size == 0 || size > d.size() - start) return std::nullopt;
            return Parts{.file = start, .file_size = size, .zlib = start + size, .zlib_size = d.size() - start - size, .length_first = true};
        }
        case kSound:
            // mp3 frames, after the format, the number of samples and how many to skip
            if (d.size() <= 9 || d[2] >> 4 != 2) return std::nullopt;
            return Parts{.file = 9, .file_size = d.size() - 9};
        case kLossless:
        case kLossless2: {
            const std::size_t start = d.size() > 2 && d[2] == 3 ? 8 : 7;
            if (d.size() <= start) return std::nullopt;
            return Parts{.zlib = start, .zlib_size = d.size() - start};
        }
        case kBinary:
            if (d.size() <= 6) return std::nullopt;
            return Parts{.file = 6, .file_size = d.size() - 6};
        default: return std::nullopt;
    }
}

bool starts_with(const View d, const std::string_view magic) {
    return d.size() >= magic.size() && std::memcmp(d.data(), magic.data(), magic.size()) == 0;
}

// one plain image of the tables and the image, which come one after the other or in two streams; old movies start with a stray end
Bytes plain_jpeg(const View tables, View image) {
    Bytes in(tables.begin(), tables.end());
    in.insert(in.end(), image.begin(), image.end());
    std::size_t pos = starts_with(in, "\xff\xd9\xff\xd8") ? 4 : 0;
    if (!starts_with(View(in).subspan(pos), "\xff\xd8")) return {};
    Bytes out = {0xff, 0xd8};
    pos += 2;
    while (in.size() - pos >= 4 && in[pos] == 0xff) {
        const uint8_t marker = in[pos + 1];
        if (marker == 0xd9 && in[pos + 2] == 0xff && in[pos + 3] == 0xd8) {
            pos += 4;
            continue;
        }
        const std::size_t size = std::size_t{in[pos + 2]} << 8 | in[pos + 3];
        if (marker < 0xc0 || (marker >= 0xd0 && marker <= 0xd9) || marker == 0xff || size < 2 || size > in.size() - pos - 2) return {};
        if (marker == 0xda) {
            out.insert(out.end(), in.begin() + static_cast<std::ptrdiff_t>(pos), in.end());
            return out;
        }
        out.insert(out.end(), in.begin() + static_cast<std::ptrdiff_t>(pos), in.begin() + static_cast<std::ptrdiff_t>(pos + 2 + size));
        pos += 2 + size;
    }
    return {};
}

/// @brief The file in a tag, as it goes to its own processor.
struct File {
    Bytes data;
    std::string_view extension;
};

std::optional<File> file_of(const Movie& m, const Tag& t, const Parts& p, const View tables) {
    const View stored = View(m.body).subspan(t.at + p.file, p.file_size);
    if (t.code == kBinary) return File{{stored.begin(), stored.end()}, ".bin"};
    if (t.code != kBits && starts_with(stored, "\x89PNG\r\n\x1a\n")) return File{{stored.begin(), stored.end()}, ".png"};
    if (t.code != kBits && starts_with(stored, "GIF89a")) return File{{stored.begin(), stored.end()}, ".gif"};
    auto jpeg = plain_jpeg(t.code == kBits ? tables : View{}, stored);
    if (jpeg.empty()) return std::nullopt;
    return File{std::move(jpeg), ".jpg"};
}

View tables_of(const Movie& m) {
    const auto t = std::ranges::find(m.tags, unsigned{kJpegTables}, &Tag::code);
    return t == m.tags.end() ? View{} : View(m.body).subspan(t->at, t->size);
}

/// @brief Where a file went, and the tag it came from.
struct Asset {
    std::size_t tag = 0;
    std::filesystem::path path;
};

struct State {
    std::vector<Asset> assets;
};

/// @brief The new body, and the file that each tag got where it changed.
struct Rebuilt {
    Bytes body;
    std::vector<Bytes> files;
};

// players take compressed movies from version 6 on
bool is_compressed(const Movie& m) { return m.kind != 'F' || m.version >= 6; }

void append(Bytes& out, const View data) { out.insert(out.end(), data.begin(), data.end()); }

// a sound with frames of one size again: some players take no others, and the room left in them compresses to nothing
Bytes repack_sound(const View sound, const std::filesystem::path& dir, const std::size_t index) {
    const auto in = dir / (format_index(index) + ".mp3");
    const auto out = dir / (format_index(index) + "_out.mp3");
    if (!write_file(in, sound.data(), sound.size())) throw std::runtime_error("Can't write " + in.string());
    Bytes repacked;
    try {
        if (MpegProcessor().repack_constant(in, out)) repacked = read_file(out);
    } catch (const Interrupted&) {
        throw;
    } catch (const std::exception& e) {
        Logger::log(LogLevel::Warning, std::string("A sound stays as it is: ") + e.what(), "SwfProcessor");
    }
    if (!repacked.empty() && smallest_zlib(repacked, 1).size() >= smallest_zlib(sound, 1).size()) repacked.clear();
    return repacked;
}

// the body with the files that got smaller, and each sound and zlib stream in its tags compressed again
Rebuilt rebuild_body(const Movie& m, const std::vector<Asset>& assets, const std::filesystem::path& dir, const ProcessingOptions& options) {
    std::vector<std::optional<Bytes>> changed(m.tags.size());
    std::vector<Bytes> files(m.tags.size());
    std::vector<const Asset*> asset_of(m.tags.size());
    for (const Asset& a : assets) {
        if (a.tag < asset_of.size()) asset_of[a.tag] = &a;
    }
    run_parallel(m.tags.size(), [&](const std::size_t i) {
        const Tag& t = m.tags[i];
        const View d = View(m.body).subspan(t.at, t.size);
        const auto p = parts_of(d, t.code);
        if (!p) return;
        Bytes file, zlib;
        if (asset_of[i] != nullptr) {
            file = read_file(asset_of[i]->path);
            if (file.size() >= p->file_size) file.clear();
        } else if (t.code == kSound && is_compressed(m)) {
            file = repack_sound(d.subspan(p->file, p->file_size), dir, i);
        }
        if (p->zlib_size > 0) {
            const View stored = d.subspan(p->zlib, p->zlib_size);
            if (Bytes raw; inflate(stored, raw)) zlib = smallest_zlib(raw, options.zopfli_iterations(raw.size()));
            if (zlib.size() >= p->zlib_size) zlib.clear();
        }
        if (file.empty() && zlib.empty()) return;
        const std::size_t head = p->file_size > 0 ? p->file : p->zlib;
        Bytes made(d.begin(), d.begin() + static_cast<std::ptrdiff_t>(head));
        if (p->file_size > 0) {
            if (p->length_first && !file.empty()) write_le32(&made[2], static_cast<uint32_t>(file.size()));
            append(made, file.empty() ? d.subspan(p->file, p->file_size) : View(file));
        }
        if (p->zlib_size > 0) append(made, zlib.empty() ? d.subspan(p->zlib, p->zlib_size) : View(zlib));
        changed[i] = std::move(made);
        files[i] = std::move(file);
    });

    Bytes out;
    out.reserve(m.body.size());
    std::size_t copied = 0;
    for (std::size_t i = 0; i < m.tags.size(); ++i) {
        if (!changed[i]) continue;
        const Tag& t = m.tags[i];
        append(out, View(m.body).subspan(copied, t.at - (t.long_form ? 6 : 2) - copied));
        const std::size_t size = changed[i]->size();
        const std::size_t at = out.size();
        out.resize(at + (t.long_form ? 6 : 2));
        const uint32_t head = t.code << 6 | (t.long_form ? 63 : static_cast<uint32_t>(size));
        out[at] = static_cast<uint8_t>(head);
        out[at + 1] = static_cast<uint8_t>(head >> 8);
        if (t.long_form) write_le32(&out[at + 2], static_cast<uint32_t>(size));
        append(out, *changed[i]);
        copied = t.at + t.size;
    }
    append(out, View(m.body).subspan(copied));
    return {.body = std::move(out), .files = std::move(files)};
}

Bytes write_movie(const Movie& m, const Bytes& body, const ProcessingOptions& options) {
    Bytes out(kHeader);
    out[1] = 'W';
    out[2] = 'S';
    out[3] = m.version;
    write_le32(&out[4], static_cast<uint32_t>(body.size() + kHeader));
    if (m.kind == 'Z') {
        const Bytes packed = smallest_lzma(body, m.dictionary, m.end_marker);
        if (packed.empty()) throw std::runtime_error("no LZMA stream decodes back");
        out[0] = 'Z';
        out.resize(kLzmaHeader);
        write_le32(&out[kHeader], static_cast<uint32_t>(packed.size() - 5));
        append(out, packed);
    } else if (is_compressed(m)) {
        const Bytes packed = smallest_zlib(body, options.zopfli_iterations(body.size()));
        if (packed.empty()) throw std::runtime_error("no zlib stream decodes back");
        out[0] = 'C';
        append(out, packed);
    } else {
        out[0] = 'F';
        append(out, body);
    }
    return out;
}

// the same tags with the same data, apart from the files that were replaced
bool same_movie(const Movie& a, const Movie& b, const std::vector<Bytes>& files) {
    if (a.version != b.version || a.tags.size() != b.tags.size()) return false;
    if (a.tags.empty()) return a.body == b.body;
    const auto bytes = [](const Movie& m, const std::size_t from, const std::size_t to) { return View(m.body).subspan(from, to - from); };
    const auto start = [](const Tag& t) { return t.at - (t.long_form ? 6 : 2); };
    if (!std::ranges::equal(bytes(a, 0, start(a.tags[0])), bytes(b, 0, start(b.tags[0]))) ||
        !std::ranges::equal(bytes(a, a.end, a.body.size()), bytes(b, b.end, b.body.size()))) {
        return false;
    }
    for (std::size_t i = 0; i < a.tags.size(); ++i) {
        const Tag& x = a.tags[i];
        const Tag& y = b.tags[i];
        const View dx = bytes(a, x.at, x.at + x.size);
        const View dy = bytes(b, y.at, y.at + y.size);
        if (x.code != y.code) return false;
        if (std::ranges::equal(dx, dy)) continue;
        const auto px = parts_of(dx, x.code);
        const auto py = parts_of(dy, y.code);
        if (!px || !py) return false;
        const std::size_t head = px->file_size > 0 ? px->file : px->zlib;
        Bytes hx(dx.begin(), dx.begin() + static_cast<std::ptrdiff_t>(head));
        if (px->length_first) write_le32(&hx[2], static_cast<uint32_t>(py->file_size));
        if (!std::ranges::equal(hx, dy.first(std::min(head, dy.size())))) return false;
        const View fx = dx.subspan(px->file, px->file_size);
        const View fy = dy.subspan(py->file, py->file_size);
        if (!std::ranges::equal(fx, fy) && !std::ranges::equal(fy, files[i])) return false;
        const View zx = dx.subspan(px->zlib, px->zlib_size);
        const View zy = dy.subspan(py->zlib, py->zlib_size);
        if (std::ranges::equal(zx, zy)) continue;
        Bytes rx, ry;
        if (!inflate(zx, rx) || !inflate(zy, ry) || rx != ry) return false;
    }
    return true;
}

} // namespace
} // namespace swf

std::optional<ExtractedContent> SwfProcessor::prepare_extraction(const std::filesystem::path& input_path) {
    Logger::log(LogLevel::Debug, "Entering prepare_extraction for " + input_path.string(), get_name());

    swf::Movie movie;
    try {
        movie = swf::read_movie(read_file(input_path));
    } catch (const swf::Damaged& e) {
        Logger::log(LogLevel::Warning, "Flash movie left as is (" + std::string(e.what()) + "): " + input_path.filename().string(), get_name());
        return std::nullopt;
    }
    if (movie.tags.empty()) {
        Logger::log(LogLevel::Warning, "Its tags can't be followed, only compressed again: " + input_path.filename().string(), get_name());
    }

    ExtractedContent content;
    content.original_path = input_path;
    content.format = ContainerFormat::Unknown;
    content.rebuild_cost = movie.body.size();
    content.temp_dir = make_temp_dir_for(input_path, "swf");
    swf::State state;
    const auto tables = swf::tables_of(movie);
    for (std::size_t i = 0; i < movie.tags.size(); ++i) {
        const auto& tag = movie.tags[i];
        const auto parts = swf::parts_of(std::span<const uint8_t>(movie.body).subspan(tag.at, tag.size), tag.code);
        // sounds are repacked when the movie is put together
        if (!parts || parts->file_size == 0 || tag.code == swf::kSound) continue;
        const auto file = swf::file_of(movie, tag, *parts, tables);
        if (!file) continue;
        const auto path = content.temp_dir / (format_index(i) + std::string(file->extension));
        if (!write_file(path, file->data)) {
            cleanup_temp_dir(content.temp_dir, get_name());
            throw std::runtime_error("Can't write " + path.string());
        }
        // players of the time don't draw progressive images
        if (file->extension == ".jpg") content.fixed_pixel_format.insert(path);
        content.extracted_files.push_back(path);
        state.assets.push_back({.tag = i, .path = path});
    }
    content.extras = std::move(state);

    Logger::log(LogLevel::Debug, "Extracted " + std::to_string(content.extracted_files.size()) + " files", get_name());
    return content;
}

std::filesystem::path SwfProcessor::finalize_extraction(const ExtractedContent& content, const ProcessingOptions& options) {
    Logger::log(LogLevel::Debug, "Entering finalize_extraction for " + content.original_path.string(), get_name());

    const auto* state = std::any_cast<swf::State>(&content.extras);
    if (state == nullptr) throw std::runtime_error("the state of the extraction is lost");
    const auto movie = swf::read_movie(read_file(content.original_path));
    const auto rebuilt = swf::rebuild_body(movie, state->assets, content.temp_dir, options);
    const auto result = swf::write_movie(movie, rebuilt.body, options);
    if (!swf::same_movie(movie, swf::read_movie(result), rebuilt.files)) {
        throw std::runtime_error("the rebuilt movie reads back differently");
    }
    cleanup_temp_dir(content.temp_dir, get_name());

    const auto output = std::filesystem::temp_directory_path() / temp_name(content.original_path, "_final", ".swf");
    if (!write_file(output, result)) {
        std::error_code ec;
        std::filesystem::remove(output, ec);
        throw std::runtime_error("Can't write " + output.string());
    }
    return output;
}

} // namespace chisel
