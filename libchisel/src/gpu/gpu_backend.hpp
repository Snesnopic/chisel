//
// Created by Giuseppe Francione on 03/12/26.
//

#ifndef CHISEL_GPU_BACKEND_HPP
#define CHISEL_GPU_BACKEND_HPP

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>

namespace chisel::gpu::detail {

inline constexpr std::size_t kMaxParts = 256;
// batches that may be on the GPU at once: one running and one ready, so it never idles
inline constexpr int kSlots = 2;

// matches CandidateInfo in the kernels
struct CandidateInfo {
    int32_t order;
    int32_t shift;
    int32_t narrow;
    int32_t max_p;
};

// candidates of one subframe priced in one go
struct Chunk {
    const int32_t* shifted;
    uint32_t bsize;
    bool new_samples;            // first chunk of the subframe: the samples have to be uploaded
    const int32_t* qc;           // [tap][candidate], 32 taps
    const CandidateInfo* info;
    std::size_t count;
    uint32_t* rice_out;
};

// one dispatch of zopfli_walk: positions [first, first + count), indices relative to the first byte the hash covers
struct ZopfliChunk {
    const uint8_t* in;            // the bytes the hash covers, then 258 zeros
    const uint16_t* same;         // per byte, as zopfli's hash has them when it reaches it
    const uint16_t* val2;
    const uint16_t* prev1;        // distance back to the previous byte on the same chain, 0 for none
    const uint16_t* prev2;
    std::size_t bytes;            // of each array above, the 258 zeros excluded
    bool new_block;               // first chunk of the block: the arrays have to be uploaded
    uint32_t instart;
    uint32_t inend;
    uint32_t first;
    uint32_t count;
    uint32_t out_positions;       // results the block has, from instart on
};

class Backend {
public:
    virtual ~Backend() = default;
    virtual std::string name() const = 0;
    // what takes long to set up, left until there is work: called before every use, from any thread
    virtual bool prepare(std::string& error) { (void)error; return true; }
    // runs both kernels over the chunk with the buffers of one slot, which only one thread uses at a time;
    // false with a reason when the work fails
    virtual bool price(int slot, const Chunk& chunk, double& seconds, std::string& error) = 0;
    // zopfli_walk over one chunk with the buffers of one slot; when last is set, copies the block's results out
    virtual bool zopfli_walk(int slot, const ZopfliChunk& chunk, bool last, uint16_t* length, uint16_t* dist,
                             uint8_t* sublen, double& seconds, std::string& error) = 0;
};

// an environment variable, nothing when it isn't set (the development switches)
inline std::optional<std::string> environment(const char* name) {
#ifdef _WIN32
    char* value = nullptr;
    std::size_t size = 0;
    if (_dupenv_s(&value, &size, name) != 0 || value == nullptr) return std::nullopt;
    std::string text(value);
    std::free(value);
    return text;
#else
    const char* value = std::getenv(name);
    return value != nullptr ? std::optional<std::string>(value) : std::nullopt;
#endif
}

// set up on first use; nullptr without a device that works
Backend* metal_backend();
Backend* opencl_backend();

} // namespace chisel::gpu::detail

#endif // CHISEL_GPU_BACKEND_HPP
