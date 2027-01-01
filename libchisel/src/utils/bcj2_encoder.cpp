//
// Created by Giuseppe Francione on 01/01/27.
//

#include "bcj2_encoder.hpp"
#include "../../include/file_utils.hpp"
#include <utility>

namespace chisel {

static constexpr int kOddsBits = 11;
static constexpr std::size_t kOperand = 4;

Bcj2Encoder::Bcj2Encoder(std::vector<std::uint64_t> file_ends) : file_ends_(std::move(file_ends)) {
    odds_.fill(1 << (kOddsBits - 1));
}

void Bcj2Encoder::add(const std::span<const std::uint8_t> data, std::vector<std::uint8_t>& main) {
    pending_.insert(pending_.end(), data.begin(), data.end());
    run(main, false);
}

void Bcj2Encoder::finish(std::vector<std::uint8_t>& main) {
    run(main, true);
    for (int i = 0; i < 5; ++i) shift_low();
}

void Bcj2Encoder::run(std::vector<std::uint8_t>& main, const bool last) {
    std::size_t at = 0;
    while (at < pending_.size()) {
        const std::uint8_t b = pending_[at];
        const bool call = b == 0xE8;
        if (!call && b != 0xE9 && !(previous_ == 0x0F && (b & 0xF0) == 0x80)) {
            main.push_back(b);
            previous_ = b;
            ++at;
            continue;
        }
        const bool whole = pending_.size() - at > kOperand;
        if (!whole && !last) break;
        const std::size_t context = call ? previous_ : b == 0xE9 ? 256 : 257;
        main.push_back(b);
        previous_ = b;
        ++at;

        const std::uint64_t position = position_ + at;
        while (file_ + 1 < file_ends_.size() && position > file_ends_[file_]) ++file_;
        const std::uint64_t file_start = file_ == 0 ? 0 : file_ends_[file_ - 1];
        const std::uint32_t distance = whole ? read_le32(&pending_[at]) : 0;
        // the decoder counts in 32 bits, from the start of the data
        const auto target = static_cast<std::int64_t>(position + kOperand) + static_cast<std::int32_t>(distance);
        const bool taken = whole && target >= static_cast<std::int64_t>(file_start) && target < static_cast<std::int64_t>(file_ends_[file_]);
        choose(context, taken);
        if (!taken) continue;
        auto& targets = call ? calls : jumps;
        targets.resize(targets.size() + kOperand);
        write_be32(&targets[targets.size() - kOperand], static_cast<std::uint32_t>(target));
        previous_ = static_cast<std::uint8_t>(distance >> 24);
        at += kOperand;
    }
    position_ += at;
    pending_.erase(pending_.begin(), pending_.begin() + static_cast<std::ptrdiff_t>(at));
}

void Bcj2Encoder::choose(const std::size_t context, const bool taken) {
    std::uint16_t& odds = odds_[context];
    const std::uint32_t bound = (range_ >> kOddsBits) * odds;
    if (taken) {
        low_ += bound;
        range_ -= bound;
        odds = static_cast<std::uint16_t>(odds - (odds >> 5));
    } else {
        range_ = bound;
        odds = static_cast<std::uint16_t>(odds + (((1 << kOddsBits) - odds) >> 5));
    }
    while (range_ < 1u << 24) {
        range_ <<= 8;
        shift_low();
    }
}

void Bcj2Encoder::shift_low() {
    if (low_ < 0xFF000000u || low_ > 0xFFFFFFFFu) {
        const auto carry = static_cast<std::uint8_t>(low_ >> 32);
        for (std::uint8_t byte = cache_; carried_ > 0; --carried_, byte = 0xFF) {
            choices.push_back(static_cast<std::uint8_t>(byte + carry));
        }
        cache_ = static_cast<std::uint8_t>(low_ >> 24);
    }
    ++carried_;
    low_ = (low_ & 0x00FFFFFF) << 8;
}

} // namespace chisel
