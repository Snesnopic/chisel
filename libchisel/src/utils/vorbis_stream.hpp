//
// Created by Giuseppe Francione on 24/12/26.
//

/**
 * @file vorbis_stream.hpp
 * @brief Vorbis packets outside their container, optimised by OptiVorbis.
 */
#ifndef CHISEL_VORBIS_STREAM_HPP
#define CHISEL_VORBIS_STREAM_HPP

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace chisel::vorbis {

using Bytes = std::vector<std::uint8_t>;

/**
 * @brief The three packets a Vorbis stream begins with.
 */
struct Headers {
    Bytes identification;
    Bytes comment;
    Bytes setup;

    bool operator==(const Headers&) const = default;
};

/// @brief The headers in a Matroska track's codec private data.
std::optional<Headers> split_headers(const Bytes& codec_private);
Bytes join_headers(const Headers& headers);

/**
 * @brief Rewrites a stream's packets with codebooks made for it. Every packet is given twice, in the same order.
 */
class Optimizer {
public:
    explicit Optimizer(const Headers& headers);
    ~Optimizer();
    Optimizer(const Optimizer&) = delete;
    Optimizer& operator=(const Optimizer&) = delete;

    enum class Kind { Audio, Skipped, Invalid };  ///< decoders skip empty packets and those that aren't audio

    /// @brief False when it's built without OptiVorbis, or the headers aren't valid or have something it can't rewrite.
    [[nodiscard]] bool ready() const noexcept { return stream_ != nullptr; }

    /// @brief First pass.
    Kind analyze(const std::uint8_t* packet, std::size_t size);

    /// @brief After the first pass: the headers to use for the new packets.
    std::optional<Headers> new_headers(const Headers& headers);

    /// @brief Second pass. The packet stays good until the next call; a skipped one comes back as it is.
    std::optional<std::span<const std::uint8_t>> optimize(const std::uint8_t* packet, std::size_t size);

private:
    void* stream_ = nullptr;
};

} // namespace chisel::vorbis

#endif // CHISEL_VORBIS_STREAM_HPP
