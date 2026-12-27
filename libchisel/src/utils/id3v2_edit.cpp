//
// Created by Giuseppe Francione on 24/12/26.
//

#include "id3v2_edit.hpp"
#include "../../include/file_utils.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include "mpeg/mpegfile.h"
#include "mpeg/id3v2/id3v2tag.h"
#include "mpeg/id3v2/frames/attachedpictureframe.h"
#include "toolkit/tbytevectorstream.h"

/**
 * @file id3v2_edit.cpp
 * @brief Reads an ID3v2 tag frame by frame and writes it back with other pictures.
 */

namespace chisel::id3v2 {

namespace fs = std::filesystem;

namespace {

using Bytes = std::vector<std::uint8_t>;
using View = std::span<const std::uint8_t>;

constexpr std::size_t kHeader = 10;

// a size stored in the file
struct SizeField {
    std::uint64_t at = 0;
    unsigned width = 4;
    bool little = false;
};

struct Place {
    std::uint64_t at = 0;
    std::uint64_t size = 0;
    bool even = false;                ///< a chunk, followed by a byte when its size is odd
    std::optional<SizeField> own;     ///< the chunk's size
    std::vector<SizeField> around;    ///< the sizes of what the tag is in
};

struct Frame {
    std::size_t at = 0;
    std::size_t body = 0;
    std::size_t size = 0;
};

struct Frames {
    std::vector<Frame> list;
    std::size_t end = 0;    ///< where the padding starts
    bool plain = false;     ///< a 2.4 tag with its sizes written as plain numbers
};

std::uint64_t get(const std::uint8_t* b, const unsigned width, const bool little) {
    std::uint64_t v = 0;
    for (unsigned i = 0; i < width; ++i) v = v << 8 | b[little ? width - 1 - i : i];
    return v;
}

Bytes put(const std::uint64_t v, const unsigned width, const bool little) {
    Bytes b(width);
    for (unsigned i = 0; i < width; ++i) b[i] = static_cast<std::uint8_t>(v >> 8 * (little ? i : width - 1 - i));
    return b;
}

void put_syncsafe(std::uint8_t* b, const std::size_t v) {
    for (int i = 0; i < 4; ++i) b[i] = static_cast<std::uint8_t>(v >> 7 * (3 - i) & 0x7f);
}

bool read_at(std::ifstream& in, const std::uint64_t at, std::uint8_t* to, const std::size_t n) {
    in.clear();
    in.seekg(static_cast<std::streamoff>(at));
    return static_cast<bool>(in.read(reinterpret_cast<char*>(to), static_cast<std::streamsize>(n)));
}

// header, frames and padding; 0 when there is no tag here
std::uint64_t tag_size(const View head) {
    if (head.size() < kHeader || std::memcmp(head.data(), "ID3", 3) != 0 || head[3] < 2 || head[3] > 4) return 0;
    std::uint64_t size = 0;
    for (const std::uint8_t b : head.subspan(6, 4)) {
        if (b & 0x80) return 0;
        size = size << 7 | b;
    }
    return kHeader + size;
}

void find_chunks(std::ifstream& in, std::uint64_t pos, const std::uint64_t end, const SizeField& kind,
                 const std::vector<SizeField>& around, std::vector<Place>& found) {
    const unsigned header = 4 + kind.width;
    for (std::array<std::uint8_t, 12> head{}; pos + header <= end && read_at(in, pos, head.data(), header);) {
        const std::uint64_t size = get(head.data() + 4, kind.width, kind.little);
        const std::uint64_t data = pos + header;
        if (size > end - data) return;
        const std::string_view id(reinterpret_cast<const char*>(head.data()), 4);
        const SizeField own{.at = pos + 4, .width = kind.width, .little = kind.little};
        if (id == "ID3 " || id == "id3 ") {
            found.push_back({.at = data, .size = size, .even = true, .own = own, .around = around});
        } else if (id == "PROP" && kind.width == 8 && size >= 4 && around.size() == 1) {
            std::vector<SizeField> outer = around;
            outer.push_back(own);
            find_chunks(in, data + 4, data + size, kind, outer, found);
        }
        pos = data + size + (size & 1);
    }
}

std::vector<Place> find_tags(std::ifstream& in, const std::uint64_t file_size) {
    std::array<std::uint8_t, 28> head{};
    if (file_size < head.size() || !read_at(in, 0, head.data(), head.size())) return {};
    const auto id = [&](const std::size_t at) { return std::string_view(reinterpret_cast<const char*>(&head[at]), 4); };
    std::vector<Place> found;
    if (const std::uint64_t size = tag_size(head); size != 0) {
        found.push_back({.at = 0, .size = size, .even = false, .own = {}, .around = {}});
    } else if ((id(0) == "RIFF" && id(8) == "WAVE") || (id(0) == "FORM" && (id(8) == "AIFF" || id(8) == "AIFC"))) {
        const SizeField form{.at = 4, .width = 4, .little = id(0) == "RIFF"};
        find_chunks(in, 12, file_size, form, {form}, found);
    } else if (id(0) == "FRM8" && id(12) == "DSD ") {
        const SizeField form{.at = 4, .width = 8, .little = false};
        find_chunks(in, 16, file_size, form, {form}, found);
    } else if (id(0) == "DSD ") {
        // the header has the file's size, then where the tag starts
        const std::uint64_t at = get(&head[20], 8, true);
        const std::uint64_t total = get(&head[12], 8, true);
        if (at >= head.size() && at < file_size && total == file_size) {
            found.push_back({.at = at, .size = file_size - at, .even = false, .own = {},
                             .around = {{.at = 12, .width = 8, .little = true}}});
        }
    }
    std::erase_if(found, [&](const Place& p) { return p.size < kHeader || p.size > file_size - p.at; });
    return found;
}

bool mentions_picture(const View data) {
    return std::string_view(reinterpret_cast<const char*>(data.data()), data.size()).find("PIC") != std::string_view::npos;
}

// the frames of a tag, if they can be followed up to its padding or its end; loose: whatever comes after them
std::optional<Frames> read_frames(const View tag, const bool loose = false) {
    const int version = tag[3];
    // an extended header may hold a checksum, a footer rules padding out; 2.4 is unsynchronised frame by frame
    if ((tag[5] & ~(version == 4 ? 0xa0 : 0x20)) != 0) return std::nullopt;
    const std::size_t field = version == 2 ? 3 : 4;
    const std::size_t header = version == 2 ? 6 : 10;
    const auto walk = [&](const unsigned bits, const bool any_end = false) -> std::optional<Frames> {
        Frames frames;
        std::size_t pos = kHeader;
        while (pos < tag.size() && tag[pos] != 0) {
            if (tag.size() - pos < header) return std::nullopt;
            if (!std::ranges::all_of(tag.subspan(pos, field), [](const std::uint8_t c) {
                    return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
                })) {
                return std::nullopt;
            }
            std::size_t size = 0;
            for (const std::uint8_t b : tag.subspan(pos + field, field)) {
                if (b >> bits != 0) return std::nullopt;
                size = size << bits | b;
            }
            if (size > tag.size() - pos - header) return std::nullopt;
            frames.list.push_back({.at = pos, .body = pos + header, .size = size});
            pos += header + size;
        }
        const View rest = tag.subspan(pos);
        if (frames.list.empty() || (any_end ? mentions_picture(rest) : std::ranges::any_of(rest, [](const std::uint8_t c) { return c != 0; }))) {
            return std::nullopt;
        }
        frames.end = pos;
        return frames;
    };
    // some taggers write 2.4 sizes as plain numbers: a tag that can be read both ways stays as it is
    auto frames = walk(version == 4 ? 7 : 8);
    if (version == 4) {
        auto plain = walk(8);
        if (frames && plain && plain->end != frames->end) return std::nullopt;
        if (!frames && plain && loose) {
            plain->plain = true;
            return plain;
        }
    }
    return frames || !loose ? frames : walk(version == 4 ? 7 : 8, true);
}

// nullopt when the data was never unsynchronised, whatever its flag says: some readers would then keep the zeros
std::optional<Bytes> remove_unsync(const View data) {
    Bytes out;
    out.reserve(data.size());
    bool valid = true;
    for (std::size_t i = 0; i < data.size(); ++i) {
        out.push_back(data[i]);
        if (data[i] != 0xff) continue;
        if (i + 1 == data.size() || data[i + 1] >= 0xe0) valid = false;
        else if (data[i + 1] == 0) ++i;
    }
    if (!valid && out.size() != data.size()) return std::nullopt;
    return out;
}

Bytes add_unsync(const View data) {
    Bytes out;
    out.reserve(data.size() + data.size() / 64);
    for (std::size_t i = 0; i < data.size(); ++i) {
        out.push_back(data[i]);
        if (data[i] == 0xff && (i + 1 == data.size() || data[i + 1] == 0 || data[i + 1] >= 0xe0)) out.push_back(0);
    }
    return out;
}

// the 2.2 and 2.3 tag without the scheme that hides sync words, or nullopt if it never had it
std::optional<Bytes> plain_tag(Bytes tag) {
    if (tag[3] == 4 || (tag[5] & 0x80) == 0) return tag;
    const auto body = remove_unsync(View(tag).subspan(kHeader));
    if (!body) return std::nullopt;
    tag.resize(kHeader);
    tag.insert(tag.end(), body->begin(), body->end());
    tag[5] &= 0x7f;
    return tag;
}

bool is_picture(const View tag, const Frame& frame) {
    return tag[3] == 2 ? std::memcmp(&tag[frame.at], "PIC", 3) == 0 : std::memcmp(&tag[frame.at], "APIC", 4) == 0;
}

// where the image starts in a picture frame, after its type and its description
std::optional<std::size_t> image_start(const View body, const int version) {
    if (body.size() < 5) return std::nullopt;
    std::size_t pos = 4;
    if (version != 2) {
        const auto mime_end = std::find(body.begin() + 1, body.end(), 0);
        if (mime_end == body.end()) return std::nullopt;
        pos = static_cast<std::size_t>(mime_end - body.begin()) + 1;
    }
    ++pos;
    // utf-16 text ends with two zeros
    const std::size_t unit = body[0] == 1 || body[0] == 2 ? 2 : 1;
    for (; pos + unit <= body.size(); pos += unit) {
        if (body[pos] == 0 && body[pos + unit - 1] == 0) return pos + unit;
    }
    return std::nullopt;
}

Bytes read_file(const fs::path& file) {
    if (file.empty()) return {};
    std::ifstream in(file, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), {});
}

// the picture frame with another image, or nullopt when the one it has isn't @p old
std::optional<Bytes> with_image(const View tag, const Frame& frame, const TagLib::ByteVector& old, const Bytes& image) {
    const int version = tag[3];
    const View header = tag.subspan(frame.at, frame.body - frame.at);
    const View stored = tag.subspan(frame.body, frame.size);
    // 2.4 frames may be unsynchronised and start with their length; compressed and encrypted ones are left alone
    const int flags = version == 2 ? 0 : header[9];
    if ((flags & ~(version == 4 ? 3 : 0)) != 0) return std::nullopt;
    const bool unsync = version == 4 && ((flags & 2) != 0 || (tag[5] & 0x80) != 0);
    const std::size_t prefix = (flags & 1) != 0 ? 4 : 0;
    if (stored.size() < prefix) return std::nullopt;

    const View after = stored.subspan(prefix);
    Bytes body(after.begin(), after.end());
    if (unsync) {
        auto plain = remove_unsync(after);
        if (!plain) return std::nullopt;
        body = std::move(*plain);
    }
    const auto start = image_start(body, version);
    if (!start || !std::ranges::equal(View(body).subspan(*start), old, {}, {}, [](const char ch) { return static_cast<std::uint8_t>(ch); })) {
        return std::nullopt;
    }
    Bytes out(header.begin(), header.end());
    if (image.empty() || std::ranges::equal(View(body).subspan(*start), image)) {
        out.insert(out.end(), stored.begin(), stored.end());
        return out;
    }
    body.resize(*start);
    body.insert(body.end(), image.begin(), image.end());
    if (prefix != 0) {
        out.resize(out.size() + 4);
        put_syncsafe(&out[out.size() - 4], body.size());
    }
    if (unsync) body = add_unsync(body);
    const std::size_t size = prefix + body.size();
    if (size >= std::size_t{1} << (version == 2 ? 24 : 28)) return std::nullopt;
    if (version == 4) {
        put_syncsafe(&out[4], size);
    } else {
        const unsigned width = version == 2 ? 3 : 4;
        std::ranges::copy(put(size, width, false), out.begin() + width);
    }
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

std::optional<Bytes> with_pictures(Bytes tag, const std::vector<fs::path>& pictures) {
    // the pictures were taken out through TagLib: both readings have to find the same ones
    TagLib::ByteVectorStream stream(TagLib::ByteVector(reinterpret_cast<const char*>(tag.data()), static_cast<unsigned>(tag.size())));
    TagLib::MPEG::File taglib(&stream, false);
    const auto& known = taglib.ID3v2Tag(true)->frameList("APIC");
    if (known.size() != pictures.size()) return std::nullopt;

    auto plain = plain_tag(std::move(tag));
    if (!plain) return std::nullopt;
    tag = std::move(*plain);
    const auto frames = read_frames(tag);
    if (!frames) return std::nullopt;

    Bytes out(tag.begin(), tag.begin() + kHeader);
    auto next = known.begin();
    auto picture = pictures.begin();
    for (const Frame& frame : frames->list) {
        const View whole = View(tag).subspan(frame.at, frame.body + frame.size - frame.at);
        if (!is_picture(tag, frame)) {
            out.insert(out.end(), whole.begin(), whole.end());
            continue;
        }
        const auto* apic = next == known.end() ? nullptr : dynamic_cast<const TagLib::ID3v2::AttachedPictureFrame*>(*next);
        if (apic == nullptr) return std::nullopt;
        const auto changed = with_image(tag, frame, apic->picture(), read_file(*picture));
        if (!changed) return std::nullopt;
        out.insert(out.end(), changed->begin(), changed->end());
        ++next;
        ++picture;
    }
    if (next != known.end() || out.size() - kHeader >= std::size_t{1} << 28) return std::nullopt;
    put_syncsafe(&out[6], out.size() - kHeader);
    return out;
}

// the tag with its pictures alone, empty if it has none, or nullopt when it can't be followed
std::optional<Bytes> only_pictures(Bytes data) {
    auto tag = plain_tag(std::move(data));
    if (!tag) return std::nullopt;
    // the extended header has a checksum of the frames that go
    if ((*tag)[3] > 2 && ((*tag)[5] & 0x40) != 0 && tag->size() >= kHeader + 4) {
        const bool synced = (*tag)[3] == 4;
        std::size_t size = 0;
        for (const std::uint8_t b : View(*tag).subspan(kHeader, 4)) size = size << (synced ? 7 : 8) | b;
        if (!synced) size += 4;
        if (size < 4 || size > tag->size() - kHeader) return std::nullopt;
        tag->erase(tag->begin() + kHeader, tag->begin() + static_cast<std::ptrdiff_t>(kHeader + size));
        (*tag)[5] &= static_cast<std::uint8_t>(~0x40);
    }
    // the footer goes too
    if ((*tag)[3] == 4) (*tag)[5] &= static_cast<std::uint8_t>(~0x10);
    // nothing but padding
    if (std::ranges::all_of(View(*tag).subspan(kHeader), [](const std::uint8_t c) { return c == 0; })) return Bytes{};
    const auto frames = read_frames(*tag, true);
    if (!frames) return std::nullopt;
    const int version = (*tag)[3];
    Bytes out(tag->begin(), tag->begin() + kHeader);
    for (const Frame& frame : frames->list) {
        if (!is_picture(*tag, frame)) continue;
        // an encrypted one needs the frame that says how
        if (version > 2 && ((*tag)[frame.at + 9] & (version == 4 ? 0x04 : 0x40)) != 0) return std::nullopt;
        const std::size_t at = out.size();
        const View whole = View(*tag).subspan(frame.at, frame.body + frame.size - frame.at);
        out.insert(out.end(), whole.begin(), whole.end());
        if (frames->plain) put_syncsafe(&out[at + 4], frame.size);
    }
    if (out.size() == kHeader) return Bytes{};
    put_syncsafe(&out[6], out.size() - kHeader);
    return out;
}

void copy_range(std::ifstream& in, std::ofstream& out, const std::uint64_t from, const std::uint64_t to) {
    in.clear();
    in.seekg(static_cast<std::streamoff>(from));
    std::vector<char> buffer(1 << 20);
    for (std::uint64_t left = to - from; left > 0 && in && out;) {
        const auto n = static_cast<std::streamsize>(std::min<std::uint64_t>(left, buffer.size()));
        in.read(buffer.data(), n);
        out.write(buffer.data(), in.gcount());
        left -= static_cast<std::uint64_t>(n);
    }
}

using Patches = std::vector<std::pair<std::uint64_t, Bytes>>;

std::uint64_t stored_size(const Place& place, const std::uint64_t size) {
    return size + (place.even ? size & 1 : 0);
}

struct Change {
    Place place;
    Bytes tag;
    Patches sizes;    ///< what to write over the sizes around the tag
};

// nothing when a size around the tag doesn't agree with it or can't hold the new value
std::optional<Patches> new_sizes(std::ifstream& in, const std::uint64_t file_size, const Place& place, const std::uint64_t size) {
    const std::uint64_t old_end = std::min(file_size, place.at + stored_size(place, place.size));
    const std::uint64_t new_end = place.at + stored_size(place, size);
    Patches sizes;
    for (const SizeField& field : place.around) {
        std::array<std::uint8_t, 8> raw{};
        if (!read_at(in, field.at, raw.data(), field.width)) return std::nullopt;
        const std::uint64_t old = get(raw.data(), field.width, field.little);
        if (old < place.size || old > file_size) return std::nullopt;
        const std::uint64_t value = old + new_end - old_end;
        if (field.width == 4 && value > UINT32_MAX) return std::nullopt;
        sizes.emplace_back(field.at, put(value, field.width, field.little));
    }
    if (place.own) sizes.emplace_back(place.own->at, put(size, place.own->width, place.own->little));
    return sizes;
}

// the first tag of the file that has as many pictures, with these in it
std::optional<Change> change_pictures(std::ifstream& in, const std::uint64_t file_size, const std::vector<fs::path>& pictures) {
    for (const Place& place : find_tags(in, file_size)) {
        Bytes data(static_cast<std::size_t>(place.size));
        if (!read_at(in, place.at, data.data(), data.size())) continue;
        const std::uint64_t size = tag_size(data);
        if (size == 0 || size > data.size()) continue;
        // a chunk may go on after its tag: zeros there are more padding
        const Bytes rest(data.begin() + static_cast<std::ptrdiff_t>(size), data.end());
        data.resize(static_cast<std::size_t>(size));
        auto tag = with_pictures(std::move(data), pictures);
        if (!tag) continue;
        if (std::ranges::any_of(rest, [](const std::uint8_t c) { return c != 0; })) {
            tag->insert(tag->end(), rest.begin(), rest.end());
        }
        auto sizes = new_sizes(in, file_size, place, tag->size());
        if (!sizes) continue;
        return Change{.place = place, .tag = std::move(*tag), .sizes = std::move(*sizes)};
    }
    return std::nullopt;
}

void write_change(const fs::path& file, std::ifstream& in, const std::uint64_t file_size, const Change& change) {
    const fs::path tmp = file.parent_path() / temp_name(file, ".id3");
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    copy_range(in, out, 0, change.place.at);
    out.write(reinterpret_cast<const char*>(change.tag.data()), static_cast<std::streamsize>(change.tag.size()));
    if (stored_size(change.place, change.tag.size()) != change.tag.size()) out.put('\0');
    copy_range(in, out, std::min(file_size, change.place.at + stored_size(change.place, change.place.size)), file_size);
    for (const auto& [at, bytes] : change.sizes) {
        out.seekp(static_cast<std::streamoff>(at));
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    out.close();
    const bool written = in.good() && out.good();
    in.close();
    std::error_code ec;
    if (written) fs::rename(tmp, file, ec);
    if (!written || ec) {
        fs::remove(tmp, ec);
        throw std::runtime_error("Can't rewrite the ID3v2 tag of " + file.string());
    }
}

} // namespace

bool can_replace_pictures(const fs::path& file, const std::size_t count) {
    std::ifstream in(file, std::ios::binary);
    // a picture without a file is one that stays as it is
    return in && change_pictures(in, fs::file_size(file), std::vector<fs::path>(count));
}

bool replace_pictures(const fs::path& file, const std::vector<fs::path>& pictures) {
    std::ifstream in(file, std::ios::binary);
    if (!in) throw std::runtime_error("Can't open " + file.string());
    const std::uint64_t file_size = fs::file_size(file);
    const auto change = change_pictures(in, file_size, pictures);
    if (change) write_change(file, in, file_size, *change);
    return change.has_value();
}

void trim_padding(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    Bytes tag(kHeader);
    if (!read_at(in, 0, tag.data(), tag.size())) return;
    const std::uint64_t size = tag_size(tag);
    const std::uint64_t file_size = fs::file_size(file);
    if (size == 0 || size > file_size) return;
    tag.resize(static_cast<std::size_t>(size));
    if (!read_at(in, 0, tag.data(), tag.size())) return;
    const auto frames = read_frames(tag);
    if (!frames || frames->end == tag.size()) return;
    tag.resize(frames->end);
    put_syncsafe(&tag[6], tag.size() - kHeader);
    write_change(file, in, file_size, {.place = {.at = 0, .size = size, .even = false, .own = {}, .around = {}}, .tag = tag, .sizes = {}});
}

bool keep_only_pictures(const fs::path& file) {
    const std::uint64_t file_size = fs::file_size(file);
    std::ifstream in(file, std::ios::binary);
    Bytes kept;
    std::uint64_t pos = 0;
    bool followed = true;
    for (std::array<std::uint8_t, kHeader> head{}; file_size - pos >= kHeader && read_at(in, pos, head.data(), head.size());) {
        const std::uint64_t size = tag_size(head);
        const std::uint64_t whole = size + (head[3] == 4 && (head[5] & 0x10) != 0 ? kHeader : 0);
        if (size == 0 || whole > file_size - pos) break;
        Bytes data(static_cast<std::size_t>(whole));
        if (!read_at(in, pos, data.data(), data.size())) break;
        pos += whole;
        if (const auto pictures = only_pictures(Bytes(data.begin(), data.begin() + static_cast<std::ptrdiff_t>(size)))) {
            kept.insert(kept.end(), pictures->begin(), pictures->end());
        } else if (mentions_picture(data)) {
            kept.insert(kept.end(), data.begin(), data.end());
            followed = false;
        }
    }
    if (kept.size() != pos) {
        write_change(file, in, file_size, {.place = {.at = 0, .size = pos, .even = false, .own = {}, .around = {}}, .tag = std::move(kept), .sizes = {}});
    }
    return followed;
}

} // namespace chisel::id3v2
