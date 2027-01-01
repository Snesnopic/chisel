//
// Created by Giuseppe Francione on 01/01/27.
//

/**
 * @file bcj2_encoder.hpp
 * @brief BCJ2: x86 code split into the code itself, the targets of calls, those of jumps, and which ones were taken out.
 */
#ifndef CHISEL_BCJ2_ENCODER_HPP
#define CHISEL_BCJ2_ENCODER_HPP

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace chisel {

/**
 * @brief Splits data given in pieces of any size. The main stream goes to the caller, the other three stay in memory.
 */
class Bcj2Encoder {
public:
    /// @param file_ends Where each file ends in the data: a target outside its file isn't one.
    explicit Bcj2Encoder(std::vector<std::uint64_t> file_ends);

    /// @brief Takes the next bytes and appends to @p main what goes to the main stream.
    void add(std::span<const std::uint8_t> data, std::vector<std::uint8_t>& main);
    /// @brief Ends the streams.
    void finish(std::vector<std::uint8_t>& main);

    std::vector<std::uint8_t> calls;  ///< absolute targets of E8, big-endian
    std::vector<std::uint8_t> jumps;  ///< absolute targets of E9 and 0F 80..8F, big-endian
    std::vector<std::uint8_t> choices; ///< range coder: whether each of those opcodes had its target taken out

private:
    void run(std::vector<std::uint8_t>& main, bool last);
    void choose(std::size_t context, bool taken);
    void shift_low();

    std::vector<std::uint64_t> file_ends_;
    std::size_t file_ = 0;
    std::vector<std::uint8_t> pending_;
    std::uint64_t position_ = 0; ///< of pending_'s first byte in the data
    std::uint8_t previous_ = 0;

    std::array<std::uint16_t, 256 + 2> odds_{};
    std::uint64_t low_ = 0;
    std::uint64_t carried_ = 1;
    std::uint32_t range_ = 0xFFFFFFFF;
    std::uint8_t cache_ = 0;
};

} // namespace chisel

#endif // CHISEL_BCJ2_ENCODER_HPP
