//
// Created by Giuseppe Francione on 24/12/26.
//

#include "vorbis_stream.hpp"
#include <iterator>

#ifdef HAVE_OPTIVORBIS
extern "C" {
void* chisel_vorbis_open(const std::uint8_t* identification, std::size_t size);
void chisel_vorbis_close(void* stream);
int chisel_vorbis_analyze(void* stream, const std::uint8_t* packet, std::size_t size);
int chisel_vorbis_optimize(void* stream, const std::uint8_t* packet, std::size_t size, const std::uint8_t** out, std::size_t* out_size);
}
#endif

/**
 * @file vorbis_stream.cpp
 * @brief The Rust bridge, one packet at a time.
 */

namespace chisel::vorbis {

std::optional<Headers> split_headers(const Bytes& p) {
    // how many packets come before the last, their sizes in the lacing Ogg uses, the packets
    if (p.empty() || p[0] != 2) return std::nullopt;
    std::size_t pos = 1;
    std::size_t sizes[2] = {};
    for (std::size_t& size : sizes) {
        std::uint8_t b = 255;
        while (b == 255) {
            if (pos == p.size()) return std::nullopt;
            b = p[pos++];
            size += b;
        }
    }
    if (sizes[0] > p.size() - pos || sizes[1] > p.size() - pos - sizes[0]) return std::nullopt;
    const auto first = p.begin() + static_cast<std::ptrdiff_t>(pos);
    const auto second = first + static_cast<std::ptrdiff_t>(sizes[0]);
    const auto third = second + static_cast<std::ptrdiff_t>(sizes[1]);
    return Headers{.identification = {first, second}, .comment = {second, third}, .setup = {third, p.end()}};
}

Bytes join_headers(const Headers& h) {
    Bytes p{2};
    for (const Bytes* packet : {&h.identification, &h.comment}) {
        p.insert(p.end(), packet->size() / 255, 255);
        p.push_back(static_cast<std::uint8_t>(packet->size() % 255));
    }
    for (const Bytes* packet : {&h.identification, &h.comment, &h.setup}) p.insert(p.end(), packet->begin(), packet->end());
    return p;
}

#ifdef HAVE_OPTIVORBIS

Optimizer::Optimizer(const Headers& h) : stream_(chisel_vorbis_open(h.identification.data(), h.identification.size())) {
    if (stream_ == nullptr) return;
    if (chisel_vorbis_analyze(stream_, h.comment.data(), h.comment.size()) < 0 || chisel_vorbis_analyze(stream_, h.setup.data(), h.setup.size()) < 0) {
        chisel_vorbis_close(stream_);
        stream_ = nullptr;
    }
}

Optimizer::~Optimizer() {
    if (stream_ != nullptr) chisel_vorbis_close(stream_);
}

Optimizer::Kind Optimizer::analyze(const std::uint8_t* packet, const std::size_t size) {
    const int kind = chisel_vorbis_analyze(stream_, packet, size);
    return kind < 0 ? Kind::Invalid : kind == 0 ? Kind::Skipped : Kind::Audio;
}

std::optional<std::span<const std::uint8_t>> Optimizer::optimize(const std::uint8_t* packet, const std::size_t size) {
    const std::uint8_t* out = nullptr;
    std::size_t out_size = 0;
    const int done = chisel_vorbis_optimize(stream_, packet, size, &out, &out_size);
    if (done < 0) return std::nullopt;
    return done == 0 ? std::span(packet, size) : std::span(out, out_size);
}

#else

Optimizer::Optimizer(const Headers&) {}
Optimizer::~Optimizer() = default;
Optimizer::Kind Optimizer::analyze(const std::uint8_t*, std::size_t) { return Kind::Invalid; }
std::optional<std::span<const std::uint8_t>> Optimizer::optimize(const std::uint8_t*, std::size_t) { return std::nullopt; }

#endif

std::optional<Headers> Optimizer::new_headers(const Headers& h) {
    Headers fresh;
    const Bytes* const old[] = {&h.identification, &h.comment, &h.setup};
    Bytes* const to[] = {&fresh.identification, &fresh.comment, &fresh.setup};
    for (int i = 0; i < 3; ++i) {
        const auto packet = optimize(old[i]->data(), old[i]->size());
        if (!packet) return std::nullopt;
        to[i]->assign(packet->begin(), packet->end());
    }
    return fresh;
}

} // namespace chisel::vorbis
