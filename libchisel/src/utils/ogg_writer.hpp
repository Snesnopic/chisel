//
// Created by Giuseppe Francione on 26/12/26.
//

/**
 * @file ogg_writer.hpp
 * @brief Puts the packets of one logical stream into Ogg pages.
 */

#ifndef CHISEL_OGG_WRITER_HPP
#define CHISEL_OGG_WRITER_HPP

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ogg/ogg.h>
#include <span>
#include <utility>
#include <vector>

namespace chisel::ogg {

constexpr std::size_t kPageHeader = 27;
constexpr std::size_t kMaxSegments = 255;
constexpr std::uint8_t kContinued = 1, kFirst = 2, kLast = 4;

class Writer {
public:
    explicit Writer(const std::uint32_t serial) : serial_(serial) {}

    [[nodiscard]] bool empty() const { return lacing_.empty(); }
    [[nodiscard]] bool fits(const std::size_t packet) const { return lacing_.size() + packet / 255 + 1 <= kMaxSegments; }

    // a packet that needs more than a page goes on in the next one
    void add(const std::span<const std::uint8_t> packet) {
        std::size_t at = 0;
        for (std::size_t left = packet.size() / 255 + 1; left > 0; --left) {
            if (lacing_.size() == kMaxSegments) {
                flush(-1);
                flags_ = kContinued;
            }
            const std::size_t n = std::min<std::size_t>(packet.size() - at, 255);
            lacing_.push_back(static_cast<std::uint8_t>(n));
            body_.insert(body_.end(), packet.begin() + static_cast<std::ptrdiff_t>(at), packet.begin() + static_cast<std::ptrdiff_t>(at + n));
            at += n;
        }
    }

    void flush(const std::int64_t position, const bool last = false) {
        std::vector<std::uint8_t> header(kPageHeader, 0);
        std::memcpy(header.data(), "OggS", 4);
        header[5] = static_cast<std::uint8_t>(flags_ | (number_ == 0 ? kFirst : 0) | (last ? kLast : 0));
        for (unsigned i = 0; i < 8; ++i) header[6 + i] = static_cast<std::uint8_t>(static_cast<std::uint64_t>(position) >> 8 * i);
        for (unsigned i = 0; i < 4; ++i) header[14 + i] = static_cast<std::uint8_t>(serial_ >> 8 * i);
        for (unsigned i = 0; i < 4; ++i) header[18 + i] = static_cast<std::uint8_t>(number_ >> 8 * i);
        header[26] = static_cast<std::uint8_t>(lacing_.size());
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

    std::vector<std::uint8_t> take() { return std::move(out_); }

private:
    std::vector<std::uint8_t> out_, lacing_, body_;
    std::uint32_t serial_ = 0, number_ = 0;
    std::uint8_t flags_ = 0;
};

} // namespace chisel::ogg

#endif // CHISEL_OGG_WRITER_HPP
