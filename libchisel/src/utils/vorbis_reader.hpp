//
// Created by Giuseppe Francione on 24/12/26.
//

/**
 * @file vorbis_reader.hpp
 * @brief Reads what Vorbis packets say of the sound, for comparing two streams.
 */
#ifndef CHISEL_VORBIS_READER_HPP
#define CHISEL_VORBIS_READER_HPP

#include "mkv_elements.hpp"
#include "vorbis_stream.hpp"
#include <cstddef>
#include <cstdint>
#include <memory>

namespace chisel::vorbis {

/**
 * @brief Decodes packets as far as the spectrum: the floor curves and the residue of every channel.
 *
 * @details Everything after that is the same arithmetic for every stream, so two streams with the same spectra play
 * the same samples in any decoder, whatever codebooks they use.
 */
class Reader {
public:
    explicit Reader(const Headers& headers);
    ~Reader();
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;

    /// @brief False when the headers aren't valid, or have the floor type no encoder has used since 2000.
    [[nodiscard]] bool ready() const noexcept { return setup_ != nullptr; }

    /**
     * @brief Adds what a packet decodes to.
     * @return False when it isn't valid, or ends early: not every decoder stops where the data does.
     */
    bool add(const std::uint8_t* packet, std::size_t size, mkv::Digest& audio);

    /// @brief Decoders skip empty packets and those that aren't audio.
    static bool skips(const std::uint8_t* packet, const std::size_t size) { return size == 0 || (packet[0] & 1) != 0; }

    /// @brief How many samples the packets so far give each channel.
    [[nodiscard]] std::uint64_t samples() const noexcept { return samples_; }

private:
    struct Setup;
    std::unique_ptr<Setup> setup_;
    std::uint64_t samples_ = 0;
    std::size_t block_ = 0;  ///< size of the last packet's block
};

} // namespace chisel::vorbis

#endif // CHISEL_VORBIS_READER_HPP
