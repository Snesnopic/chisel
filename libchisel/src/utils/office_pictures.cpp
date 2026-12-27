//
// Created by Giuseppe Francione on 27/12/26.
//

#include "office_pictures.hpp"
#include "../../include/file_utils.hpp"
#include <algorithm>
#include <array>
#include <functional>
#include <map>
#include <ranges>
#include <set>
#include <stdexcept>

namespace chisel::office {
namespace {

using View = std::span<const uint8_t>;

const Path kWord{u"WordDocument"}, kData{u"Data"}, kTable0{u"0Table"}, kTable1{u"1Table"};
const Path kWorkbook{u"Workbook"};
const Path kSlides{u"PowerPoint Document"}, kSlidePictures{u"Pictures"};

// OfficeArt records
constexpr unsigned kBlipStore = 0xF001, kShape = 0xF004, kStoreEntry = 0xF007;
constexpr std::size_t kEntryFixed = 36;    // of a store entry, before its name
// workbook records
constexpr unsigned kBoundSheet = 0x85, kFilePass = 0x2F, kContinue = 0x3C, kDbCell = 0xD7, kGroup = 0xEB, kSst = 0xFC, kExtSst = 0xFF,
                   kIndex = 0x20B, kBof = 0x809, kDefaultColumnWidth = 0x55;
constexpr std::size_t kLargestRecord = 8224;

struct Unexpected : std::runtime_error {
    using std::runtime_error::runtime_error;
};

uint32_t u8(const View d, const std::size_t at) {
    if (at >= d.size()) throw Unexpected("a structure past the end of its stream");
    return d[at];
}

uint32_t u16(const View d, const std::size_t at) {
    if (at > d.size() || d.size() - at < 2) throw Unexpected("a structure past the end of its stream");
    return read_le16(&d[at]);
}

uint32_t u32(const View d, const std::size_t at) {
    if (at > d.size() || d.size() - at < 4) throw Unexpected("a structure past the end of its stream");
    return read_le32(&d[at]);
}

View part(const View d, const std::size_t at, const std::size_t size) {
    if (at > d.size() || size > d.size() - at) throw Unexpected("a structure past the end of its stream");
    return d.subspan(at, size);
}

bool all_zero(const View d) {
    return std::ranges::all_of(d, [](const uint8_t b) { return b == 0; });
}

// ─── OfficeArt ───────────────────────────────────────────

struct Record {
    unsigned version = 0, instance = 0, type = 0;
    std::size_t at = 0, data = 0, end = 0;
};

Record record_at(const View d, const std::size_t at, const std::size_t end) {
    if (at > end || end - at < 8) throw Unexpected("a drawing record that is cut short");
    const auto head = u16(d, at);
    const std::size_t size = u32(d, at + 4);
    if (size > end - at - 8) throw Unexpected("a drawing record longer than what holds it");
    return {.version = head & 15, .instance = head >> 4, .type = u16(d, at + 2), .at = at, .data = at + 8, .end = at + 8 + size};
}

bool is_blip(const Record& r) { return (r.type >= 0xF01A && r.type <= 0xF01F) || r.type == 0xF029 || r.type == 0xF02A; }

// the picture inside a blip; nothing for the kinds chisel has no use for
std::optional<Picture> picture_in(const Path& stream, const View d, const Record& r) {
    // one or two ids of 16 bytes come first
    const std::size_t start = r.data + (r.instance & 1 ? 32 : 16);
    Picture p{.stream = stream, .lengths = {{stream, r.at + 4}}};
    if (r.type <= 0xF01C) {
        // a metafile, compressed after 34 bytes about it
        constexpr std::size_t kPacked = 28, kMethod = 32, kHeader = 34;
        if (start + kHeader >= r.end || u8(d, start + kMethod) != 0 || u32(d, start + kPacked) != r.end - start - kHeader) return std::nullopt;
        p.at = start + kHeader;
        p.lengths.push_back({stream, start + kPacked});
    } else {
        p.at = start + 1;
        static constexpr std::array<uint8_t, 4> kPng{0x89, 'P', 'N', 'G'};
        static constexpr std::array<uint8_t, 3> kJpeg{0xFF, 0xD8, 0xFF};
        if (p.at + kPng.size() > r.end) return std::nullopt;
        const auto file = d.subspan(p.at, r.end - p.at);
        if (r.type == 0xF01E && std::ranges::equal(file.first(kPng.size()), kPng)) {
            p.extension = ".png";
        } else if ((r.type == 0xF01D || r.type == 0xF02A) && std::ranges::equal(file.first(kJpeg.size()), kJpeg)) {
            p.extension = ".jpg";
        } else {
            return std::nullopt;
        }
    }
    p.size = r.end - p.at;
    return p;
}

// the picture held by a store entry itself, counted by the fields in lengths too
void add_embedded(Document& doc, const Path& stream, const View d, const Record& entry, std::vector<Field> lengths) {
    const std::size_t at = entry.data + kEntryFixed + u8(d, entry.data + 33);
    if (at >= entry.end) return;
    const auto blip = record_at(d, at, entry.end);
    if (!is_blip(blip)) throw Unexpected("a picture of an unknown kind");
    auto picture = picture_in(stream, d, blip);
    if (!picture) return;
    lengths.push_back({stream, entry.at + 4});
    if (u32(d, entry.data + 20) == blip.end - blip.at) lengths.push_back({stream, entry.data + 20});
    picture->lengths.insert(picture->lengths.end(), lengths.begin(), lengths.end());
    doc.pictures.push_back(std::move(*picture));
}

// the store entries inside the containers from begin to end
void find_entries(const View d, const std::size_t begin, const std::size_t end, const int depth, std::vector<Record>& found) {
    for (auto at = begin; end - at >= 8;) {
        const auto r = record_at(d, at, end);
        if (r.type == kStoreEntry) {
            if (r.end - r.data < kEntryFixed) throw Unexpected("a picture entry that is cut short");
            found.push_back(r);
        } else if (r.version == 15 && depth < 32) {
            find_entries(d, r.data, r.end, depth + 1, found);
        }
        at = r.end;
    }
}

// pairs the pictures in the blips of a stream with the entries of another one that tell where they are
void add_delayed(Document& doc, const Path& stream, const std::vector<Record>& blips, const Path& index, const std::vector<Record>& entries) {
    const View d = doc.streams.at(stream), i = doc.streams.at(index);
    if (blips.empty()) return;
    std::map<std::size_t, Picture> pictures;
    std::set<std::size_t> starts;
    for (const auto& blip : blips) {
        starts.insert(blip.at);
        if (auto p = picture_in(stream, d, blip)) pictures.emplace(blip.at, std::move(*p));
    }
    for (const auto& entry : entries) {
        const auto size = u32(i, entry.data + 20), at = u32(i, entry.data + 28);
        if (size == 0 || at == 0xFFFFFFFF || at < blips.front().at) continue;
        if (!starts.contains(at)) {
            // an entry that no shape uses may point anywhere
            if (u32(i, entry.data + 24) == 0) continue;
            throw Unexpected("a picture entry that points to no picture");
        }
        doc.pointers.push_back({.field = {index, entry.data + 28}, .target = stream});
        if (const auto p = pictures.find(at); p != pictures.end()) p->second.lengths.push_back({index, entry.data + 20});
    }
    for (auto& [at, picture] : pictures) doc.pictures.push_back(std::move(picture));
}

// ─── PowerPoint ──────────────────────────────────────────

void read_slides(Document& doc) {
    const View d = doc.streams.at(kSlidePictures), index = doc.streams.at(kSlides);
    std::vector<Record> blips, entries;
    for (std::size_t at = 0; at < d.size(); at = blips.back().end) {
        if (all_zero(d.subspan(at))) break;
        blips.push_back(record_at(d, at, d.size()));
        if (!is_blip(blips.back())) throw Unexpected("a picture of an unknown kind");
    }
    find_entries(index, 0, index.size(), 0, entries);
    add_delayed(doc, kSlidePictures, blips, kSlides, entries);
}

// ─── Word ────────────────────────────────────────────────

/// @brief The header of a Word document, with the pairs of position and length of what is in its table stream.
struct Fib {
    Path table;
    std::size_t pairs = 0;
};

std::optional<Fib> read_fib(const Document& doc) {
    const View w = doc.streams.at(kWord);
    // Word 97 on, not encrypted
    constexpr unsigned kEncrypted = 0x100, kSecondTable = 0x200;
    if (u16(w, 0) != 0xA5EC || u16(w, 2) < 0xC0 || u16(w, 10) & kEncrypted) return std::nullopt;
    if (u16(w, 32) != 14 || u16(w, 62) != 22 || u16(w, 152) < 0x5D) return std::nullopt;
    const auto& table = u16(w, 10) & kSecondTable ? kTable1 : kTable0;
    if (!doc.streams.contains(table)) return std::nullopt;
    return Fib{.table = table, .pairs = 154};
}

struct Range {
    std::size_t at = 0, size = 0;
};

Range table_part(const Document& doc, const Fib& fib, const unsigned which) {
    const View w = doc.streams.at(kWord);
    const Range r{.at = u32(w, fib.pairs + 8 * which), .size = u32(w, fib.pairs + 8 * which + 4)};
    (void)part(doc.streams.at(fib.table), r.size == 0 ? 0 : r.at, r.size);
    return r;
}

/// @brief What a property modifier says about the data stream.
struct DataPointer {
    std::size_t at = 0;       ///< of its operand
    bool picture = false;     ///< it points to a picture or to other binary data, else to more modifiers
};

// the positions in the data stream found among the modifiers in a stream from at to end
void read_modifiers(const View d, std::size_t at, const std::size_t end, std::vector<DataPointer>& found) {
    constexpr unsigned kPictureLocation = 0x6A03, kIsObject = 0x080A, kTableDefinition = 0xD608, kChangeTabs = 0xC615;
    std::vector<DataPointer> pictures;
    bool object = false;
    while (at < end && end - at >= 2) {
        const auto code = u16(d, at);
        at += 2;
        std::size_t size = 0;
        switch (code >> 13) {
            case 0: case 1: size = 1; break;
            case 2: case 4: case 5: size = 2; break;
            case 3: size = 4; break;
            case 7: size = 3; break;
            default:
                size = 1 + u8(d, at);
                if (code == kTableDefinition) {
                    size = 1 + u16(d, at);
                } else if (code == kChangeTabs && size == 256) {
                    const std::size_t removed = u8(d, at + 1);
                    size = 2 + 4 * removed;
                    size += 1 + 3 * u8(d, at + size);
                }
        }
        if (size > end - at) throw Unexpected("a property longer than what holds it");
        if (code == kPictureLocation) pictures.push_back({.at = at, .picture = true});
        // more properties than fit in a page, and those of a table
        if (code == 0x6645 || code == 0x6646 || code == 0x646B) found.push_back({.at = at});
        if (code == kIsObject) object = d[at] != 0;
        at += size;
    }
    // the number is the name of an object's storage then
    if (!object) found.insert(found.end(), pictures.begin(), pictures.end());
}

// goes through the pages with the properties of characters or paragraphs
void read_pages(const Document& doc, const Fib& fib, const bool paragraphs, std::vector<DataPointer>& found) {
    constexpr std::size_t kPage = 512;
    const View w = doc.streams.at(kWord), table = doc.streams.at(fib.table);
    const auto list = table_part(doc, fib, paragraphs ? 13 : 12);
    if (list.size < 4) return;
    const std::size_t pages = (list.size - 4) / 8;
    for (std::size_t i = 0; i < pages; ++i) {
        const std::size_t base = (u32(table, list.at + 4 * (pages + 1) + 4 * i) & 0x3FFFFF) * kPage;
        const auto page = part(w, base, kPage);
        const std::size_t runs = page[kPage - 1], entry = paragraphs ? 13 : 1;
        for (std::size_t run = 0; run < runs; ++run) {
            std::size_t at = 2 * std::size_t{u8(page, 4 * (runs + 1) + entry * run)};
            if (at == 0) continue;
            std::size_t size = u8(page, at++);
            if (paragraphs) {
                // the size counts words, and the number of the style comes before the properties
                size = size != 0 ? 2 * size - 1 : 2 * std::size_t{u8(page, at++)};
                if (size < 2) continue;
                at += 2;
                size -= 2;
            }
            if (at + size > kPage) throw Unexpected("properties past the end of their page");
            std::vector<DataPointer> inside;
            read_modifiers(page, at, at + size, inside);
            for (auto& p : inside) found.push_back({.at = base + p.at, .picture = p.picture});
        }
    }
}

constexpr std::size_t kInlineHeader = 68;    // of the structure of an inline picture

/// @brief One of the structures in the data stream.
struct Chunk {
    std::size_t end = 0;
    bool picture = false;
};

// the picture structure at from: its shape, then the pictures it uses
void read_inline_shape(Document& doc, const std::size_t from, const std::size_t end) {
    constexpr unsigned kShapeFile = 0x66, kInShape = 0x64;
    const View d = doc.streams.at(kData);
    if (u16(d, from + 4) != kInlineHeader) return;
    const auto kind = u16(d, from + 6);
    if (kind != kInShape && kind != kShapeFile) return;
    std::size_t at = from + kInlineHeader;
    if (kind == kShapeFile) at += 1 + u8(d, at);
    const auto shape = record_at(d, at, end);
    if (shape.type != kShape) throw Unexpected("a picture without its shape");
    for (at = shape.end; at < end;) {
        const auto r = record_at(d, at, end);
        if (r.type == kStoreEntry) {
            if (r.end - r.data < kEntryFixed) throw Unexpected("a picture entry that is cut short");
            add_embedded(doc, kData, d, r, {{kData, from}});
        } else if (is_blip(r)) {
            if (auto p = picture_in(kData, d, r)) {
                p->lengths.push_back({kData, from});
                doc.pictures.push_back(std::move(*p));
            }
        } else {
            throw Unexpected("a picture of an unknown kind");
        }
        at = r.end;
    }
}

// inline pictures, in a stream where the properties of the text point to them
void read_inline_pictures(Document& doc, const Fib& fib) {
    const View d = doc.streams.at(kData), table = doc.streams.at(fib.table);
    std::vector<std::pair<Path, DataPointer>> found;
    const auto keep = [&found](const Path& stream, const std::vector<DataPointer>& pointers) {
        for (const auto& p : pointers) found.emplace_back(stream, p);
    };
    std::vector<DataPointer> in_pages, in_pieces;
    read_pages(doc, fib, false, in_pages);
    read_pages(doc, fib, true, in_pages);
    keep(kWord, in_pages);
    // properties of whole pieces of text come before the list of the pieces
    const auto pieces = table_part(doc, fib, 33);
    for (std::size_t at = pieces.at, end = pieces.at + pieces.size; at < end && u8(table, at) == 1;) {
        const std::size_t size = u16(table, at + 1);
        if (size > end - at - 3) throw Unexpected("properties longer than what holds them");
        read_modifiers(table, at + 3, at + 3 + size, in_pieces);
        at += 3 + size;
    }
    keep(fib.table, in_pieces);

    std::map<std::size_t, Chunk> chunks;
    for (std::size_t i = 0; i < found.size(); ++i) {
        const auto [stream, pointer] = found[i];
        const std::size_t at = u32(doc.streams.at(stream), pointer.at);
        if (at >= d.size()) {
            if (pointer.picture) continue;
            throw Unexpected("properties past the end of the data stream");
        }
        // special characters that aren't pictures have a zero there, which stays right whatever moves
        if (pointer.picture && at == 0 && u16(d, 4) != kInlineHeader) continue;
        doc.pointers.push_back({.field = {stream, pointer.at}, .target = kData});
        const std::size_t size = pointer.picture ? u32(d, at) : 2 + u16(d, at);
        if (size > d.size() - at || (pointer.picture && (size < 6 || u16(d, at + 4) > size))) {
            throw Unexpected("a structure longer than the data stream");
        }
        const auto [chunk, added] = chunks.emplace(at, Chunk{.end = at + size, .picture = pointer.picture});
        if (!added && (chunk->second.end != at + size || chunk->second.picture != pointer.picture)) {
            throw Unexpected("two structures in the same place");
        }
        if (added && !pointer.picture) {
            std::vector<DataPointer> inside;
            read_modifiers(d, at + 2, at + size, inside);
            keep(kData, inside);
        }
    }
    // everything has to be accounted for: something else could be pointed to from somewhere unknown
    std::size_t reached = 0;
    for (const auto& [at, chunk] : chunks) {
        if (at < reached) throw Unexpected("structures of the data stream that overlap");
        if (!all_zero(d.subspan(reached, at - reached))) throw Unexpected("unknown data in the data stream");
        reached = chunk.end;
    }
    if (!all_zero(d.subspan(reached))) throw Unexpected("unknown data in the data stream");
    for (const auto& [at, chunk] : chunks) {
        if (chunk.picture) read_inline_shape(doc, at, chunk.end);
    }
}

// the pictures of floating shapes, after everything else in the main stream
void read_floating_pictures(Document& doc, const Fib& fib) {
    const View w = doc.streams.at(kWord), table = doc.streams.at(fib.table);
    const auto drawings = table_part(doc, fib, 50);
    if (drawings.size == 0) return;
    std::vector<Record> entries;
    const auto group = record_at(table, drawings.at, drawings.at + drawings.size);
    find_entries(table, group.data, group.end, 0, entries);

    std::map<std::size_t, Record> blips;
    for (const auto& entry : entries) {
        const std::size_t at = u32(table, entry.data + 28);
        if (u32(table, entry.data + 20) == 0 || at >= w.size() || w.size() - at < 8) continue;
        const std::size_t size = u32(w, at + 4);
        if (size > w.size() - at - 8) continue;
        if (const auto r = record_at(w, at, w.size()); is_blip(r)) blips.emplace(at, r);
    }
    // text and properties stay where they are: only what comes after them can move
    std::vector<Record> last;
    for (const auto& r : blips | std::views::values | std::views::reverse) {
        if (last.empty() ? !all_zero(w.subspan(r.end)) : r.end != last.front().at) break;
        last.insert(last.begin(), r);
    }
    if (last.empty()) return;
    add_delayed(doc, kWord, last, fib.table, entries);
    // the end of what matters in the stream
    constexpr std::size_t kUsedBytes = 64;
    doc.pointers.push_back({.field = {kWord, kUsedBytes}, .target = kWord});
}

// ─── splicing ────────────────────────────────────────────

/// @brief Bytes of a stream to be replaced by others.
struct Edit {
    std::size_t at = 0, size = 0;
    Bytes data{};
};

// where a position of the stream goes; the edits are sorted
std::size_t moved(const std::vector<Edit>& edits, const std::size_t position) {
    std::size_t to = position;
    for (const auto& e : edits) {
        if (e.at + e.size > position) {
            if (e.at < position) throw Unexpected("a position inside a picture");
            break;
        }
        to = to - e.size + e.data.size();
    }
    return to;
}

Bytes splice(const View d, const std::vector<Edit>& edits) {
    Bytes out;
    std::size_t copied = 0;
    for (const auto& e : edits) {
        if (e.at < copied) throw Unexpected("pictures that overlap");
        out.insert(out.end(), d.begin() + static_cast<std::ptrdiff_t>(copied), d.begin() + static_cast<std::ptrdiff_t>(e.at));
        out.insert(out.end(), e.data.begin(), e.data.end());
        copied = e.at + e.size;
    }
    out.insert(out.end(), d.begin() + static_cast<std::ptrdiff_t>(copied), d.end());
    return out;
}

void put(Bytes& d, const std::size_t at, const std::size_t value) {
    if (value > 0xFFFFFFFF) throw Unexpected("a stream that is too long");
    write_le32(&d[at], static_cast<uint32_t>(value));
}

// ─── Excel ───────────────────────────────────────────────

// where the positions of the workbook are; its records are followed from the first to the last
std::vector<std::size_t> workbook_pointers(const View d, const std::vector<Range>& records, const std::size_t group) {
    std::vector<std::size_t> pointers;
    std::map<std::size_t, unsigned> type_at;
    for (const auto& r : records) type_at.emplace(r.at, u16(d, r.at));
    const auto add = [&](const std::size_t field, const std::size_t to, const std::initializer_list<unsigned> types) {
        // what comes before the pictures stays there
        if (to <= group) return;
        const auto r = type_at.find(to);
        if (r == type_at.end() || std::ranges::find(types, r->second) == types.end()) throw Unexpected("a position that leads to no record");
        pointers.push_back(field);
    };
    for (const auto& r : records) {
        const auto data = r.at + 4, end = data + r.size;
        switch (u16(d, r.at)) {
            case kBoundSheet:
                add(data, u32(d, data), {kBof});
                break;
            case kIndex:
                if (r.size < 16) throw Unexpected("an index that is cut short");
                add(data + 12, u32(d, data + 12), {kDefaultColumnWidth});
                for (auto at = data + 16; at + 4 <= end; at += 4) add(at, u32(d, at), {kDbCell});
                break;
            case kExtSst:
                // each has the position of a string, and how far it is from the start of its record
                for (auto at = data + 2; at + 8 <= end; at += 8) {
                    const std::size_t to = u32(d, at), into = u16(d, at + 4);
                    if (into > to) throw Unexpected("a position that leads to no record");
                    add(at, to - into, {kSst, kContinue});
                }
                break;
            default: break;
        }
    }
    return pointers;
}

// joins the records of the drawing group, and finds the pictures in it
void read_workbook(Document& doc) {
    Bytes& d = doc.streams.at(kWorkbook);
    std::vector<Range> records;
    std::vector<std::size_t> group;
    for (std::size_t at = 0; d.size() - at >= 4;) {
        const unsigned type = u16(d, at);
        const std::size_t size = u16(d, at + 2);
        if (type == 0 && all_zero(View(d).subspan(at))) break;
        if (records.empty() && (type != kBof || size < 4 || u16(d, at + 4) != 0x600)) return;
        if (type == kFilePass) return;
        (void)part(d, at + 4, size);
        const bool follows = !group.empty() && group.back() + 1 == records.size();
        if (type == kGroup) {
            if (!group.empty() && !follows) throw Unexpected("two groups of drawings");
            group.push_back(records.size());
        } else if (type == kContinue && follows) {
            group.push_back(records.size());
        }
        records.push_back({.at = at, .size = size});
        at += 4 + size;
    }
    if (group.empty()) return;

    // full records but the last, those of the group first
    DrawingGroup joined{.at = records[group.front()].at};
    std::vector<Edit> headers;
    for (std::size_t i = 0; i < group.size(); ++i) {
        const auto& r = records[group[i]];
        const bool own = u16(d, r.at) == kGroup;
        if (own && joined.own != i) throw Unexpected("drawing records in an unusual order");
        if (r.size != kLargestRecord && i + 1 != group.size()) throw Unexpected("drawing records of an unusual size");
        if (own) ++joined.own;
        if (i > 0) headers.push_back({.at = r.at, .size = 4});
        joined.size += r.size;
    }
    auto pointers = workbook_pointers(d, records, joined.at);
    for (auto& at : pointers) {
        put(d, at, moved(headers, u32(d, at)));
        at = moved(headers, at);
    }
    d = splice(d, headers);

    const std::size_t begin = joined.at + 4, end = begin + joined.size;
    std::vector<Picture> pictures;
    const auto all = record_at(d, begin, end);
    for (auto at = all.data; all.end - at >= 8;) {
        const auto store = record_at(d, at, all.end);
        if (store.type == kBlipStore) {
            for (auto e = store.data; e < store.end;) {
                const auto entry = record_at(d, e, store.end);
                if (entry.type != kStoreEntry || entry.end - entry.data < kEntryFixed) throw Unexpected("a picture of an unknown kind");
                add_embedded(doc, kWorkbook, d, entry, {{kWorkbook, all.at + 4}, {kWorkbook, store.at + 4}});
                e = entry.end;
            }
        }
        at = store.end;
    }
    for (const auto at : pointers) doc.pointers.push_back({.field = {kWorkbook, at}, .target = kWorkbook});
    doc.group = joined;
}

// splits the drawing group into records again
Bytes split_workbook(Bytes d, const DrawingGroup& group, std::vector<std::size_t> pointers) {
    std::vector<Edit> headers;
    const auto header = [&](const std::size_t i) {
        const auto size = std::min(kLargestRecord, group.size - i * kLargestRecord);
        Bytes h(4);
        write_le16(h.data(), i < group.own ? kGroup : kContinue);
        write_le16(h.data() + 2, static_cast<uint16_t>(size));
        return h;
    };
    std::ranges::copy(header(0), d.begin() + static_cast<std::ptrdiff_t>(group.at));
    for (std::size_t i = 1; i * kLargestRecord < group.size; ++i) {
        headers.push_back({.at = group.at + 4 + i * kLargestRecord, .size = 0, .data = header(i)});
    }
    for (const auto at : pointers) put(d, at, moved(headers, u32(d, at)));
    return splice(d, headers);
}

// embedded documents and cabinets: a stream that is one file and nothing else
void add_whole_streams(Document& doc) {
    for (const auto& [path, d] : doc.streams) {
        const auto starts = [&d](const std::string_view magic) { return d.size() > 36 && std::equal(magic.begin(), magic.end(), d.begin()); };
        Picture p{.stream = path, .size = d.size()};
        if (path.back() == u"Package" && starts("PK\x03\x04")) {
            const auto holds = [&d](const std::string_view name) { return std::ranges::search(d, name).begin() != d.end(); };
            p.extension = holds("word/document") ? ".docx" : holds("xl/workbook") ? ".xlsx" : holds("ppt/presentation") ? ".pptx" : ".zip";
        } else if (path.size() == 1 && starts("MSCF") && read_le32(&d[8]) == d.size()) {
            p.extension = ".cab";
        } else {
            continue;
        }
        doc.pictures.push_back(std::move(p));
    }
}

}

bool is_wanted(const cfbf::Entry& entry, const std::span<const uint8_t> head) {
    if (entry.storage) return false;
    for (const auto& name : {kWord, kData, kTable0, kTable1, kWorkbook, kSlides, kSlidePictures}) {
        if (entry.path == name) return true;
    }
    const auto starts = [&head](const std::string_view magic) { return head.size() >= magic.size() && std::equal(magic.begin(), magic.end(), head.begin()); };
    return (entry.path.back() == u"Package" && starts("PK\x03\x04")) || (entry.path.size() == 1 && starts("MSCF"));
}

Document open(cfbf::Streams streams) {
    Document doc{.streams = std::move(streams)};
    // a part that turns out to be unusual is left alone, and the others aren't
    const auto attempt = [&doc](const std::string& what, const std::function<void(Document&)>& read) {
        Document next = doc;
        try {
            read(next);
        } catch (const Unexpected& e) {
            doc.skipped.push_back(what + ": " + e.what());
            return;
        }
        doc = std::move(next);
    };
    const auto has = [&doc](const Path& name) { return doc.streams.contains(name); };
    if (has(kSlides) && has(kSlidePictures)) attempt("pictures of the slides", read_slides);
    if (has(kWorkbook)) attempt("pictures of the workbook", read_workbook);
    if (has(kWord)) {
        std::optional<Fib> fib;
        attempt("the document", [&fib](Document& d) { fib = read_fib(d); });
        if (fib && has(kData)) attempt("inline pictures", [&fib](Document& d) { read_inline_pictures(d, *fib); });
        if (fib) attempt("floating pictures", [&fib](Document& d) { read_floating_pictures(d, *fib); });
    }
    add_whole_streams(doc);
    return doc;
}

std::span<const uint8_t> bytes_of(const Document& document, const Picture& picture) {
    return View(document.streams.at(picture.stream)).subspan(picture.at, picture.size);
}

cfbf::Streams replace(const Document& document, const std::vector<Bytes>& files) {
    std::map<Path, std::vector<Edit>> edits;
    std::map<Field, std::size_t> removed;    // modulo 2^32, as pictures may also get longer
    for (std::size_t i = 0; i < document.pictures.size(); ++i) {
        const auto& p = document.pictures[i];
        if (files[i].empty()) continue;
        edits[p.stream].push_back({.at = p.at, .size = p.size, .data = files[i]});
        for (const auto& field : p.lengths) removed[field] += p.size - files[i].size();
    }
    std::map<Path, Bytes> changed;
    const auto writable = [&](const Path& stream) -> Bytes& {
        const auto [it, added] = changed.try_emplace(stream);
        if (added) it->second = document.streams.at(stream);
        return it->second;
    };
    for (auto& [stream, list] : edits) {
        std::ranges::sort(list, {}, &Edit::at);
        (void)writable(stream);
    }
    for (const auto& [field, bytes] : removed) {
        Bytes& d = writable(field.stream);
        put(d, field.at, u32(d, field.at) - bytes);
    }
    for (const auto& pointer : document.pointers) {
        const auto target = edits.find(pointer.target);
        if (target == edits.end()) continue;
        const std::size_t from = u32(document.streams.at(pointer.field.stream), pointer.field.at);
        put(writable(pointer.field.stream), pointer.field.at, moved(target->second, from));
    }
    for (const auto& [stream, list] : edits) {
        Bytes d = splice(changed.at(stream), list);
        if (stream == kWorkbook) {
            auto group = document.group.value();
            group.size = moved(list, group.at + 4 + group.size) - group.at - 4;
            std::vector<std::size_t> pointers;
            for (const auto& pointer : document.pointers) {
                if (pointer.target == kWorkbook) pointers.push_back(moved(list, pointer.field.at));
            }
            d = split_workbook(std::move(d), group, std::move(pointers));
        }
        changed.at(stream) = std::move(d);
    }
    return changed;
}

} // namespace chisel::office
