//
// Created by Giuseppe Francione on 24/12/26.
//

#include "mp4_boxes.hpp"
#include "../../include/file_utils.hpp"
#include <algorithm>
#include <cstring>

/**
 * @file mp4_boxes.cpp
 * @brief Box headers, and the search for offsets where they aren't expected.
 */

namespace chisel::mp4 {

std::vector<Box> parse_boxes(std::ifstream& in, const uint64_t range_start, const uint64_t range_end) {
    std::vector<Box> boxes;
    uint64_t pos = range_start;

    while (pos + 8 <= range_end) {
        uint8_t hdr[16];
        in.seekg(static_cast<std::streamoff>(pos));
        in.read(reinterpret_cast<char*>(hdr), 8);
        if (!in) throw Damaged("truncated box header");

        Box box;
        box.start = pos;
        const uint32_t size32 = read_be32(hdr);
        box.fourcc.assign(reinterpret_cast<char*>(hdr + 4), 4);

        if (size32 == 1) {
            if (pos + 16 > range_end) throw Damaged("truncated largesize box header");
            in.read(reinterpret_cast<char*>(hdr + 8), 8);
            if (!in) throw Damaged("truncated largesize box header");
            box.header_size = 16;
            box.total_size = read_be64(hdr + 8);
        } else if (size32 == 0) {
            box.header_size = 8;
            box.total_size = range_end - pos;
            box.explicit_size = false;
        } else {
            box.header_size = 8;
            box.total_size = size32;
        }

        // compared without adding: a 64-bit largesize could wrap pos around and loop forever
        if (box.total_size < box.header_size || box.total_size > range_end - pos) {
            throw Damaged("box '" + box.fourcc + "' size out of range");
        }

        boxes.push_back(box);
        pos += box.total_size;
        if (!box.explicit_size) break; // consumed the rest of the range
    }

    return boxes;
}

namespace {

bool search_offsets(std::ifstream& in, uint64_t pos, const uint64_t end, const uint64_t file_size,
                    const std::vector<uint64_t>& known) {
    bool fixed = false;
    constexpr size_t kOverlap = 16; // size, fourcc, version and flags, entry count
    std::vector<uint8_t> buf(1 << 20);
    while (pos < end) {
        // read past the end of the range: a table's header may be all that lies before it
        const auto want = static_cast<size_t>(std::min<uint64_t>(buf.size(), file_size - pos));
        in.clear();
        in.seekg(static_cast<std::streamoff>(pos));
        in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(want));
        if (!in) throw std::runtime_error("mp4: read failed");
        for (size_t i = 0; i + 8 <= want && pos + i < end; ++i) {
            const uint8_t* const type = buf.data() + i + 4;
            const auto is = [&](const char* fourcc) { return std::memcmp(type, fourcc, 4) == 0; };
            if (is("stco") || is("co64")) {
                if (i + kOverlap > want) continue;
                // the entry count has to fit in the file, or it's just four bytes of something else
                const uint64_t entries = pos + i + kOverlap;
                const uint64_t width = is("co64") ? 8 : 4;
                if (read_be32(buf.data() + i + 12) > (file_size - entries) / width) continue;
                if (!std::binary_search(known.begin(), known.end(), entries)) throw Damaged("chunk offsets outside a sample table");
            } else if (is("iloc") || is("saio") || is("gps ") || is("cmov")) {
                const uint32_t size = read_be32(buf.data() + i);
                if (size <= 1 || (size >= 8 && size <= file_size - pos - i)) fixed = true;
            }
        }
        if (want < buf.size() || pos + want >= end + kOverlap) break;
        pos += want - kOverlap + 1;
    }
    return fixed;
}

} // namespace

bool has_fixed_offsets(std::ifstream& in, const std::vector<Box>& top, const uint64_t file_size,
                       std::vector<std::pair<uint64_t, uint64_t>> skipped, std::vector<uint64_t> tables) {
    std::sort(tables.begin(), tables.end());
    for (const auto& box : top) {
        if (box.fourcc == "mdat") skipped.emplace_back(box.payload_start(), box.payload_size());
    }
    std::sort(skipped.begin(), skipped.end());

    bool fixed = false;
    uint64_t pos = 0;
    for (const auto& [start, length] : skipped) {
        if (start > pos) fixed = search_offsets(in, pos, start, file_size, tables) || fixed;
        pos = std::max(pos, start + length);
    }
    if (pos < file_size) fixed = search_offsets(in, pos, file_size, file_size, tables) || fixed;
    return fixed;
}

} // namespace chisel::mp4
