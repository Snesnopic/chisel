//
// Created by Giuseppe Francione on 24/12/26.
//

#include "stream_search.hpp"
#include "../../include/thread_pool.hpp"
#include "../../include/zopfli_compressor.hpp"
// the largest block size is among the experimental parameters
#define ZSTD_STATIC_LINKING_ONLY
#include <zstd.h>
#include <brotli/decode.h>
#include <brotli/encode.h>
#include <bzlib.h>
#include <libdeflate.h>
#include <lzma.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>
#include <stdexcept>
#include <utility>

namespace chisel {

namespace {

struct Coders {
    ZSTD_CCtx* c = ZSTD_createCCtx();
    ZSTD_DCtx* d = ZSTD_createDCtx();
    libdeflate_compressor* deflate = libdeflate_alloc_compressor(12);
    libdeflate_decompressor* inflate = libdeflate_alloc_decompressor();
    Coders() { if (!c || !d || !deflate || !inflate) throw std::bad_alloc(); }
    ~Coders() {
        ZSTD_freeCCtx(c);
        ZSTD_freeDCtx(d);
        libdeflate_free_compressor(deflate);
        libdeflate_free_decompressor(inflate);
    }
    Coders(const Coders&) = delete;
    Coders& operator=(const Coders&) = delete;
};

Coders& coders() {
    thread_local Coders c;
    return c;
}

// zero keeps what level 22 has
struct Setting {
    int min_match, target_length, block_size;
};

// each one wins on some data: the first two on most of it, short blocks where the statistics change often
constexpr std::array<Setting, 7> kSettings = {{{0, 0, 0}, {0, ZSTD_TARGETLENGTH_MAX, 0}, {4, 0, 65536}, {5, 0, 32768}, {4, 0, 0}, {0, 0, 32768}, {0, 0, 8192}}};
// on whole files hardly anything but the size of the blocks makes a difference
constexpr std::array<Setting, 7> kFileSettings = {{{0, 0, 0}, {0, ZSTD_TARGETLENGTH_MAX, 0}, {0, 0, 98304}, {0, 0, 81920}, {0, 0, 65536}, {0, 0, 32768}, {0, 0, 16384}}};

struct BrotliSetting {
    uint32_t window, block, postfix, direct, plain_literals;
};

// quality 11 leaves the block size and the distance codes to its caller, and no choice suits every file
constexpr std::array<BrotliSetting, 8> kBrotliSettings = {{{24, 0, 0, 0, 0}, {24, 0, 2, 16, 0}, {24, 16, 2, 60, 0}, {24, 17, 1, 12, 0},
                                                           {24, 16, 0, 15, 0}, {24, 16, 0, 0, 0}, {24, 0, 0, 0, 1}, {16, 0, 0, 0, 0}}};

std::vector<uint8_t> encode_zstd(const std::span<const uint8_t> raw, const Setting& s, const bool content_size) {
    ZSTD_CCtx* c = coders().c;
    ZSTD_CCtx_reset(c, ZSTD_reset_session_and_parameters);
    ZSTD_CCtx_setParameter(c, ZSTD_c_compressionLevel, ZSTD_maxCLevel());
    ZSTD_CCtx_setParameter(c, ZSTD_c_contentSizeFlag, content_size);
    if (s.min_match) ZSTD_CCtx_setParameter(c, ZSTD_c_minMatch, s.min_match);
    if (s.target_length) ZSTD_CCtx_setParameter(c, ZSTD_c_targetLength, s.target_length);
    if (s.block_size) ZSTD_CCtx_setParameter(c, ZSTD_c_maxBlockSize, s.block_size);
    std::vector<uint8_t> out(ZSTD_compressBound(raw.size()));
    const std::size_t n = ZSTD_compress2(c, out.data(), out.size(), raw.data(), raw.size());
    out.resize(ZSTD_isError(n) ? 0 : n);
    return out;
}

// what BrotliEncoderCompress writes, with a look at the stop flag between pieces
std::vector<uint8_t> encode_brotli(const std::span<const uint8_t> raw, const BrotliSetting& s) {
    const std::unique_ptr<BrotliEncoderState, decltype(&BrotliEncoderDestroyInstance)> state(
        BrotliEncoderCreateInstance(nullptr, nullptr, nullptr), BrotliEncoderDestroyInstance);
    if (!state) throw std::runtime_error("Failed to create brotli encoder");
    BrotliEncoderSetParameter(state.get(), BROTLI_PARAM_QUALITY, 11);
    BrotliEncoderSetParameter(state.get(), BROTLI_PARAM_LGWIN, s.window);
    BrotliEncoderSetParameter(state.get(), BROTLI_PARAM_MODE, BROTLI_DEFAULT_MODE);
    BrotliEncoderSetParameter(state.get(), BROTLI_PARAM_SIZE_HINT, static_cast<uint32_t>(std::min<std::size_t>(raw.size(), UINT32_MAX)));
    if (s.block) BrotliEncoderSetParameter(state.get(), BROTLI_PARAM_LGBLOCK, s.block);
    if (s.postfix || s.direct) {
        BrotliEncoderSetParameter(state.get(), BROTLI_PARAM_NPOSTFIX, s.postfix);
        BrotliEncoderSetParameter(state.get(), BROTLI_PARAM_NDIRECT, s.direct);
    }
    BrotliEncoderSetParameter(state.get(), BROTLI_PARAM_DISABLE_LITERAL_CONTEXT_MODELING, s.plain_literals);

    std::vector<uint8_t> out(BrotliEncoderMaxCompressedSize(raw.size()));
    std::size_t available_out = out.size();
    uint8_t* next_out = out.data();
    const uint8_t* next_in = raw.data();
    std::size_t left = raw.size();
    do {
        check_stop();
        // the encoder cuts its own blocks, so the pieces don't change its output
        std::size_t piece = std::min<std::size_t>(left, 256 * 1024);
        left -= piece;
        const auto op = left == 0 ? BROTLI_OPERATION_FINISH : BROTLI_OPERATION_PROCESS;
        if (!BrotliEncoderCompressStream(state.get(), op, &piece, &next_in, &available_out, &next_out, nullptr) || piece != 0) {
            throw std::runtime_error("Brotli compression failed");
        }
    } while (left > 0);
    if (!BrotliEncoderIsFinished(state.get())) throw std::runtime_error("Brotli compression failed");
    out.resize(out.size() - available_out);
    return out;
}

// index of the smallest one that isn't empty, the first among equals
std::size_t smallest(const std::vector<std::vector<uint8_t>>& all) {
    std::size_t best = 0;
    for (std::size_t i = 1; i < all.size(); ++i) {
        if (!all[i].empty() && (all[best].empty() || all[i].size() < all[best].size())) best = i;
    }
    return best;
}

} // namespace

std::vector<uint8_t> smallest_zstd(const std::span<const uint8_t> raw) {
    std::vector<uint8_t> best, check;
    for (const Setting& s : kSettings) {
        std::vector<uint8_t> t = encode_zstd(raw, s, false);
        if (t.empty() || (!best.empty() && t.size() >= best.size())) continue;
        if (decode_zstd_frame(t, raw.size(), check) && std::ranges::equal(check, raw)) best = std::move(t);
    }
    return best;
}

std::vector<uint8_t> smallest_zstd_file(const std::span<const uint8_t> raw) {
    std::vector<std::vector<uint8_t>> all(kFileSettings.size());
    run_parallel(all.size(), [&](const std::size_t i) {
        check_stop();
        all[i] = encode_zstd(raw, kFileSettings[i], true);
    });
    std::vector<uint8_t> check;
    auto& best = all[smallest(all)];
    if (best.empty() || !decode_zstd_frame(best, raw.size(), check) || !std::ranges::equal(check, raw)) throw std::runtime_error("zstd compression failed");
    return std::move(best);
}

std::vector<uint8_t> smallest_brotli(const std::span<const uint8_t> raw) {
    if (raw.empty()) return {6};
    std::vector<std::vector<uint8_t>> all(kBrotliSettings.size());
    run_parallel(all.size(), [&](const std::size_t i) { all[i] = encode_brotli(raw, kBrotliSettings[i]); });
    check_stop();
    auto& best = all[smallest(all)];
    std::string why;
    const auto check = decode_brotli_stream(best, why);
    if (!check || !std::ranges::equal(*check, raw)) throw std::runtime_error("Brotli compression failed");
    return std::move(best);
}

std::optional<std::vector<uint8_t>> decode_brotli_stream(const std::span<const uint8_t> packed, std::string& why) {
    BrotliDecoderState* state = BrotliDecoderCreateInstance(nullptr, nullptr, nullptr);
    if (!state) throw std::runtime_error("Failed to create brotli decoder");

    std::vector<uint8_t> decompressed;
    std::size_t available_in = packed.size();
    const uint8_t* next_in = packed.data();

    constexpr std::size_t chunk_size = 65536;
    std::vector<uint8_t> chunk(chunk_size);

    BrotliDecoderResult result;
    do {
        std::size_t available_out = chunk_size;
        uint8_t* next_out = chunk.data();

        result = BrotliDecoderDecompressStream(
            state, &available_in, &next_in, &available_out, &next_out, nullptr);

        if (result == BROTLI_DECODER_RESULT_ERROR) {
            const BrotliDecoderErrorCode code = BrotliDecoderGetErrorCode(state);
            BrotliDecoderDestroyInstance(state);
            // invalid arguments, failed allocations and unreachable states are chisel's, the rest the stream's
            if (code <= BROTLI_DECODER_ERROR_INVALID_ARGUMENTS) {
                throw std::runtime_error(std::string("Brotli decompression failed: ") + BrotliDecoderErrorString(code));
            }
            why = BrotliDecoderErrorString(code);
            return std::nullopt;
        }

        const std::size_t written = chunk_size - available_out;
        if (written > 0) {
            decompressed.insert(decompressed.end(), chunk.data(), chunk.data() + written);
        }
    } while (result == BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT);

    // NEEDS_MORE_INPUT here means the stream is truncated (no more input will ever come);
    // leftover available_in after SUCCESS means trailing garbage after the end of the stream.
    // Brotli has no concatenation support, so both cases indicate a corrupt/malformed file.
    const bool truncated = (result == BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT);
    const bool trailing_garbage = (result == BROTLI_DECODER_RESULT_SUCCESS && available_in > 0);
    BrotliDecoderDestroyInstance(state);

    if (truncated || trailing_garbage) {
        why = truncated ? "stream ends early" : "data after the end of the stream";
        return std::nullopt;
    }
    return decompressed;
}

bool decode_zstd_frame(const std::span<const uint8_t> packed, const std::size_t limit, std::vector<uint8_t>& out) {
    ZSTD_DCtx* d = coders().d;
    ZSTD_DCtx_reset(d, ZSTD_reset_session_only);
    out.resize(limit);
    ZSTD_inBuffer in = {packed.data(), packed.size(), 0};
    ZSTD_outBuffer to = {out.data(), out.size(), 0};
    // zero only when the frame is over and all of it is out
    std::size_t left = 1;
    for (std::size_t was = 1; left != 0 && !ZSTD_isError(left) && was != in.pos + to.pos;) {
        was = in.pos + to.pos;
        left = ZSTD_decompressStream(d, &to, &in);
    }
    out.resize(to.pos);
    return left == 0 && in.pos == packed.size();
}

std::vector<uint8_t> smallest_bzip2(const std::span<const uint8_t> raw) {
    std::vector<uint8_t> best, check;
    for (int level = 9; level > 5; --level) {
        // all the levels whose block holds everything write the same
        if (level < 9 && raw.size() <= static_cast<std::size_t>(level) * 100000 - 19) break;
        std::vector<uint8_t> t(raw.size() + raw.size() / 100 + 600);
        auto n = static_cast<unsigned>(t.size());
        if (BZ2_bzBuffToBuffCompress(reinterpret_cast<char*>(t.data()), &n, reinterpret_cast<char*>(const_cast<uint8_t*>(raw.data())),
                                     static_cast<unsigned>(raw.size()), level, 0, 0) != BZ_OK) continue;
        t.resize(n);
        if (!best.empty() && t.size() >= best.size()) continue;
        if (decode_bzip2_stream(t, raw.size(), check) && std::ranges::equal(check, raw)) best = std::move(t);
    }
    return best;
}

bool decode_bzip2_stream(const std::span<const uint8_t> packed, const std::size_t limit, std::vector<uint8_t>& out) {
    bz_stream s{};
    if (BZ2_bzDecompressInit(&s, 0, 0) != BZ_OK) throw std::bad_alloc();
    // a byte more than allowed, so that the end of a full stream is still read
    out.resize(limit + 1);
    s.next_in = reinterpret_cast<char*>(const_cast<uint8_t*>(packed.data()));
    s.avail_in = static_cast<unsigned>(packed.size());
    s.next_out = reinterpret_cast<char*>(out.data());
    s.avail_out = static_cast<unsigned>(out.size());
    const int r = BZ2_bzDecompress(&s);
    out.resize(out.size() - s.avail_out);
    const bool ok = r == BZ_STREAM_END && s.avail_in == 0 && out.size() <= limit;
    BZ2_bzDecompressEnd(&s);
    return ok;
}

namespace {

constexpr std::size_t kLzmaProps = 5;

struct LzmaModel {
    uint32_t lc, lp, pb;
};

// data in words of 4 or 8 bytes, text, code and the usual setting: within 0.01% of the smallest of all 75 on a disc's data
constexpr std::array<LzmaModel, 8> kLzmaModels = {{{3, 0, 2}, {0, 3, 3}, {4, 0, 0}, {1, 2, 2}, {1, 3, 0}, {0, 0, 0}, {4, 0, 3}, {1, 3, 3}}};

lzma_options_lzma sized_stream(lzma_options_lzma o, const std::size_t size, const bool end_marker) {
    o.ext_flags = end_marker ? LZMA_LZMA1EXT_ALLOW_EOPM : 0;
    lzma_set_ext_size(o, end_marker ? LZMA_VLI_UNKNOWN : lzma_vli{size});
    return o;
}

std::vector<uint8_t> encode_lzma(const std::span<const uint8_t> raw, const uint32_t dictionary, const bool end_marker, const LzmaModel& model) {
    lzma_options_lzma o{};
    if (lzma_lzma_preset(&o, 9 | LZMA_PRESET_EXTREME)) return {};
    // a window larger than the content only takes memory
    o.dict_size = std::max<uint32_t>(LZMA_DICT_SIZE_MIN, static_cast<uint32_t>(std::min<uint64_t>(dictionary, raw.size())));
    o.lc = model.lc;
    o.lp = model.lp;
    o.pb = model.pb;
    o = sized_stream(o, raw.size(), end_marker);
    const lzma_filter f[2] = {{LZMA_FILTER_LZMA1EXT, &o}, {LZMA_VLI_UNKNOWN, nullptr}};
    std::vector<uint8_t> out(raw.size() + raw.size() / 4 + 1024);
    std::size_t n = kLzmaProps;
    out[0] = static_cast<uint8_t>((model.pb * 5 + model.lp) * 9 + model.lc);
    for (int i = 0; i < 4; ++i) out[static_cast<std::size_t>(i) + 1] = static_cast<uint8_t>(dictionary >> 8 * i);
    if (lzma_raw_buffer_encode(f, nullptr, raw.data(), raw.size(), out.data(), &n, out.size()) != LZMA_OK) return {};
    out.resize(n);
    return out;
}

} // namespace

std::vector<uint8_t> smallest_lzma(const std::span<const uint8_t> raw, const uint32_t dictionary, const bool end_marker) {
    std::array<std::vector<uint8_t>, kLzmaModels.size()> all;
    run_parallel(all.size(), [&](const std::size_t i) { all[i] = encode_lzma(raw, dictionary, end_marker, kLzmaModels[i]); });
    std::vector<uint8_t> best;
    for (auto& t : all) {
        if (t.empty() || (!best.empty() && t.size() >= best.size())) continue;
        bool marked = false;
        const auto check = decode_lzma_stream(t, raw.size(), marked);
        if (check && marked == end_marker && std::ranges::equal(*check, raw)) best = std::move(t);
    }
    return best;
}

std::optional<std::vector<uint8_t>> decode_lzma_stream(const std::span<const uint8_t> packed, const std::size_t size, bool& end_marker) {
    if (packed.size() <= kLzmaProps) return std::nullopt;
    lzma_filter f[2] = {{LZMA_FILTER_LZMA1, nullptr}, {LZMA_VLI_UNKNOWN, nullptr}};
    if (lzma_properties_decode(&f[0], nullptr, packed.data(), kLzmaProps) != LZMA_OK) return std::nullopt;
    auto o = *static_cast<lzma_options_lzma*>(f[0].options);
    std::free(f[0].options);
    // no larger window than there is to look back at
    o.dict_size = std::max<uint32_t>(LZMA_DICT_SIZE_MIN, static_cast<uint32_t>(std::min<uint64_t>(o.dict_size, size)));
    // read to its end marker first, then as a stream that only its size ends
    for (const bool marked : {true, false}) {
        lzma_options_lzma sized = sized_stream(o, size, marked);
        const lzma_filter g[2] = {{LZMA_FILTER_LZMA1EXT, &sized}, {LZMA_VLI_UNKNOWN, nullptr}};
        std::vector<uint8_t> out(size);
        std::size_t in_pos = kLzmaProps;
        std::size_t out_pos = 0;
        const lzma_ret ret = lzma_raw_buffer_decode(g, nullptr, packed.data(), &in_pos, packed.size(), out.data(), &out_pos, out.size());
        if (ret == LZMA_OK && in_pos == packed.size() && out_pos == size) {
            end_marker = marked;
            return out;
        }
    }
    return std::nullopt;
}

std::vector<uint8_t> smallest_zlib(const std::span<const uint8_t> raw, const unsigned iterations) {
    std::vector<uint8_t> best, check;
    auto consider = [&](std::vector<uint8_t>&& t) {
        if (t.empty() || (!best.empty() && t.size() >= best.size())) return;
        if (decode_zlib_stream(t, raw.size(), check) && std::ranges::equal(check, raw)) best = std::move(t);
    };
    std::vector<uint8_t> t(libdeflate_zlib_compress_bound(coders().deflate, raw.size()));
    t.resize(libdeflate_zlib_compress(coders().deflate, raw.data(), raw.size(), t.data(), t.size()));
    consider(std::move(t));
    consider(ZopfliCompressor::compress(raw, iterations, ZopfliFormat::ZLIB));
    return best;
}

bool decode_zlib_stream(const std::span<const uint8_t> packed, const std::size_t limit, std::vector<uint8_t>& out) {
    out.resize(limit);
    std::size_t used = 0, got = 0;
    const libdeflate_result r = libdeflate_zlib_decompress_ex(coders().inflate, packed.data(), packed.size(), out.data(), out.size(), &used, &got);
    out.resize(r == LIBDEFLATE_SUCCESS ? got : 0);
    return r == LIBDEFLATE_SUCCESS && used == packed.size();
}

} // namespace chisel
