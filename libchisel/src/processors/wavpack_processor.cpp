//
// Created by Giuseppe Francione on 19/10/25.
//

#include "../../include/wavpack_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/audio_metadata_util.hpp"
#include "../../include/thread_pool.hpp"
#include <wavpack.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>
#include "file_utils.hpp"


namespace chisel {

namespace {
// .wvc correction files share the same "wvpk" block signature as regular .wv files
// (so the MIME sniffer and, in turn, the executor can dispatch one directly here on
// its own), but they can never be unpacked standalone: their content is only
// meaningful alongside their .wv counterpart, already merged in via OPEN_WVC below.
// libwavpack's own error message for this case isn't reliable to pattern-match on
// (it varies depending on the correction file's internal structure/size), so detect
// this purely from the extension instead.
bool is_correction_file(const std::filesystem::path& p) {
    auto ext = p.extension().string();
    for (auto& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return ext == ".wvc";
}

struct CloseContext {
    void operator()(WavpackContext* ctx) const noexcept { WavpackCloseFile(ctx); }
};
using Context = std::unique_ptr<WavpackContext, CloseContext>;

struct CloseStream {
    void operator()(FILE* f) const noexcept { std::fclose(f); }
};

using Bytes = std::vector<uint8_t>;

constexpr int kFormatQmodes = 0xff;           // the qmode bits a file stores
constexpr uint32_t kMaxWrapper = 16777216;    // libwavpack reads no more than this
constexpr uint32_t kPrimer = 128;

// OPEN_WVC auto-loads a sibling .wvc correction file, without which a hybrid-mode
// source would be silently decoded as its lossy-only approximation
Context open_source(const std::filesystem::path& p, std::string& error) {
    char message[128]{};
    Context ctx(WavpackOpenFileInput(p.string().c_str(), message,
                                     OPEN_TAGS | OPEN_WVC | OPEN_WRAPPER | OPEN_ALT_TYPES | OPEN_DSD_NATIVE, 0));
    error = message;
    return ctx;
}

// everything about a stream besides its samples, wrapper and tags
struct Format {
    WavpackConfig config{};
    int64_t samples = 0;
    int mode = 0;
    std::vector<unsigned char> identities;
    uint32_t layout = 0;
    std::array<unsigned char, 256> order{};
    std::string extension;
    unsigned char file_format = 0;

    explicit Format(WavpackContext* ctx) {
        mode = WavpackGetMode(ctx);
        samples = WavpackGetNumSamples64(ctx);
        config.bytes_per_sample = WavpackGetBytesPerSample(ctx);
        config.bits_per_sample  = WavpackGetBitsPerSample(ctx);
        config.num_channels     = WavpackGetNumChannels(ctx);
        config.sample_rate      = static_cast<int32_t>(WavpackGetSampleRate(ctx));
        config.channel_mask     = WavpackGetChannelMask(ctx);
        config.qmode            = WavpackGetQualifyMode(ctx) & kFormatQmodes;
        // without it the bits of floating-point samples are stored as integers
        if (mode & MODE_FLOAT) config.float_norm_exp = WavpackGetFloatNormExp(ctx);
        identities.resize(static_cast<std::size_t>(config.num_channels) + 1);
        WavpackGetChannelIdentities(ctx, identities.data());
        layout = WavpackGetChannelLayout(ctx, nullptr);
        if (config.qmode & QMODE_REORDERED_CHANS && layout & 0xff) WavpackGetChannelLayout(ctx, order.data());
        extension = WavpackGetFileExtension(ctx);
        file_format = WavpackGetFileFormat(ctx);
    }

    [[nodiscard]] bool same_as(const Format& o) const {
        return samples == o.samples && (mode & MODE_FLOAT) == (o.mode & MODE_FLOAT) &&
               config.bytes_per_sample == o.config.bytes_per_sample &&
               config.bits_per_sample == o.config.bits_per_sample &&
               config.num_channels == o.config.num_channels && config.sample_rate == o.config.sample_rate &&
               config.channel_mask == o.config.channel_mask && config.qmode == o.config.qmode &&
               config.float_norm_exp == o.config.float_norm_exp && identities == o.identities &&
               layout == o.layout && order == o.order && file_format == o.file_format;
    }
};

int collect_block(void* id, void* data, const int32_t size) noexcept {
    try {
        const auto* p = static_cast<const uint8_t*>(data);
        static_cast<Bytes*>(id)->insert(static_cast<Bytes*>(id)->end(), p, p + size);
        return 1;
    } catch (...) {
        return 0;
    }
}

// opens an encoder writing its blocks to sink; a null wrapper lets libwavpack make a header up
Context open_encoder(const Format& format, Bytes& sink, Bytes* wrapper) {
    Context ctx(WavpackOpenFileOutput(collect_block, &sink, nullptr));
    if (!ctx) throw std::runtime_error("WavPack output open failed");
    const auto check = [&](const int ok) {
        if (!ok) throw std::runtime_error(std::string("WavPack: ") + WavpackGetErrorMessage(ctx.get()));
    };
    std::string extension = format.extension;
    WavpackSetFileInformation(ctx.get(), extension.data(), format.file_format);
    if (wrapper) check(WavpackAddWrapper(ctx.get(), wrapper->data(), static_cast<uint32_t>(wrapper->size())));
    WavpackConfig config = format.config;
    check(WavpackSetConfiguration64(ctx.get(), &config, format.samples, format.identities.data()));
    if (!(config.qmode & QMODE_REORDERED_CHANS))
        WavpackSetChannelLayout(ctx.get(), format.layout, nullptr);
    else if (format.layout & 0xff)
        WavpackSetChannelLayout(ctx.get(), format.layout, format.order.data());
    check(WavpackPackInit(ctx.get()));
    return ctx;
}

void pack(WavpackContext* ctx, std::vector<int32_t>& pcm, const uint32_t samples) {
    if (!WavpackPackSamples(ctx, pcm.data(), samples) || !WavpackFlushSamples(ctx))
        throw std::runtime_error(std::string("WavPack: ") + WavpackGetErrorMessage(ctx));
}

// gives the blocks of a piece encoded on its own their place in the stream
void set_block_index(Bytes& blocks, const uint64_t index) {
    constexpr std::size_t header = 32, checksum = 6;
    std::size_t at = 0;
    while (at < blocks.size()) {
        uint8_t* b = blocks.data() + at;
        const std::size_t left = blocks.size() - at;
        const std::size_t size = left < header ? 0 : static_cast<std::size_t>(read_le32(b + 4)) + 8;
        if (size < header + checksum || size > left || std::memcmp(b, "wvpk", 4) != 0 ||
            b[size - checksum] != 0x2f || b[size - checksum + 1] != 2)
            throw std::runtime_error("WavPack: unexpected block layout");
        b[10] = static_cast<uint8_t>(index >> 32);
        write_le32(b + 16, static_cast<uint32_t>(index));
        uint32_t sum = 0xffffffff;
        for (std::size_t i = 0; i < size - checksum; i += 2) sum = sum * 3 + read_le16(b + i);
        write_le32(b + size - 4, sum);
        at += size;
    }
}

Bytes take_wrapper(WavpackContext* ctx) {
    const uint32_t n = WavpackGetWrapperBytes(ctx);
    const unsigned char* p = WavpackGetWrapperData(ctx);
    Bytes data;
    if (n && p) data.assign(p, p + n);
    WavpackFreeWrapper(ctx);
    return data;
}

// whether a header is the one libwavpack makes up for a stream of unknown length, with
// sizes that match no file: chisel used to put it in place of the original's
bool is_placeholder_header(const Format& format, const Bytes& header) {
    if (header.empty() || format.file_format != WP_FORMAT_WAV) return false;
    Format unknown = format;
    unknown.samples = -1;
    unknown.config.block_samples = 0;
    Bytes blocks;
    const Context ctx = open_encoder(unknown, blocks, nullptr);
    std::vector<int32_t> silence(std::size_t{kPrimer} * static_cast<std::size_t>(format.config.num_channels));
    pack(ctx.get(), silence, kPrimer);
    uint32_t size = 0;
    const auto* made_up = blocks.empty() ? nullptr
                                         : static_cast<const uint8_t*>(WavpackGetWrapperLocation(blocks.data(), &size));
    return made_up && size == header.size() && std::memcmp(made_up, header.data(), size) == 0;
}

void copy_tags(WavpackContext* in, WavpackContext* out, const std::string_view who) {
    const auto copy = [&](const int count, const auto name_of, const auto value_of, const auto append) {
        for (int i = 0; i < count; ++i) {
            char name[256];
            if (!name_of(in, i, name, static_cast<int>(sizeof(name)))) continue;
            const int size = value_of(in, name, nullptr, 0);
            if (size <= 0) continue;
            std::vector<char> value(static_cast<std::size_t>(size) + 1);
            if (value_of(in, name, value.data(), size + 1) > 0 && !append(out, name, value.data(), size))
                Logger::log(LogLevel::Warning, std::string("Failed to append tag: ") + name, who);
        }
    };
    copy(WavpackGetNumTagItems(in), WavpackGetTagItemIndexed, WavpackGetTagItem, WavpackAppendTagItem);
    copy(WavpackGetNumBinaryTagItems(in), WavpackGetBinaryTagItemIndexed, WavpackGetBinaryTagItem,
         WavpackAppendBinaryTagItem);
    if (!WavpackWriteTag(out)) Logger::log(LogLevel::Warning, "Failed to write tags", who);
}
}

void WavPackProcessor::recompress(const std::filesystem::path& input,
                                  const std::filesystem::path& output, const ProcessingOptions &options) {
    Logger::log(LogLevel::Debug, "Entering recompress for " + input.string(), get_name());

    if (is_correction_file(input)) {
        Logger::log(LogLevel::Debug, "Skipping standalone WavPack correction file: " + input.string(), get_name());
        std::vector<uint8_t> data;
        if (!read_file(input, data) || !write_file(output, data))
            throw std::runtime_error("WavPack: failed to pass through correction file");
        return;
    }

    const auto leave_as_is = [&](const LogLevel level, const std::string& why) {
        Logger::log(level, why + ", left as is: " + input.string(), get_name());
        std::filesystem::copy_file(input, output, std::filesystem::copy_options::overwrite_existing);
    };

    std::string error;
    const Context in = open_source(input, error);
    if (!in) return leave_as_is(LogLevel::Warning, "Damaged WavPack (" + error + ")");

    Format format(in.get());
    if (format.config.qmode & QMODE_DSD_AUDIO) return leave_as_is(LogLevel::Info, "WavPack with DSD audio");
    if (format.samples <= 0) return leave_as_is(LogLevel::Info, "WavPack with no audio");

    Bytes header = take_wrapper(in.get());
    if (header.size() >= kMaxWrapper) return leave_as_is(LogLevel::Info, "WavPack with a header chisel can't read");
    if (!options.preserve_metadata || is_placeholder_header(format, header)) header.clear();

    const bool lossless = format.mode & MODE_LOSSLESS;
    // a lossy source's MD5 is of the audio before the loss
    const bool with_md5 = lossless && format.mode & MODE_MD5;

    // pieces of one block each, encoded from scratch: long blocks save more than the search
    // loses by not knowing the previous one, and the output doesn't depend on the threads.
    // a block must stay under 1 MB, too little for 131072 stereo samples of 32 bits
    const auto channels = static_cast<std::size_t>(format.config.num_channels);
    uint32_t piece = format.config.bytes_per_sample > 3 ? 65536 : 131072;
    // files can have thousands of channels: keep a piece's samples within 8 MB or so
    while (piece > 16384 && piece * channels > (std::size_t{1} << 21)) piece /= 2;
    format.config.block_samples = static_cast<int>(piece);
    format.config.flags = CONFIG_VERY_HIGH_FLAG | CONFIG_EXTRA_MODE | (with_md5 ? CONFIG_MD5_CHECKSUM : 0);
    format.config.xmode = 6;

    std::unique_ptr<FILE, CloseStream> out(chisel::open_file(output, "wb"));
    if (!out) throw std::runtime_error("Cannot open output file");
    const auto write = [&](const Bytes& data) {
        if (std::fwrite(data.data(), 1, data.size(), out.get()) != data.size())
            throw std::runtime_error("WavPackProcessor: can't write " + output.string());
    };

    const auto total = static_cast<uint64_t>(format.samples);
    // a damaged header can promise any length, so only so many pieces are planned at once
    constexpr uint64_t round = 4096;
    std::vector<Bytes> done;
    uint64_t next_read = 0, next_written = 0;
    std::mutex read_mutex, write_mutex;
    bool damaged = false;
    // the first piece's encoder also writes what follows the audio
    Bytes first_blocks;
    Context first;

    const auto encode_next = [&](std::size_t) {
        std::vector<int32_t> pcm;
        uint64_t k;
        uint32_t samples;
        {
            const std::scoped_lock lock(read_mutex);
            if (damaged) return;
            k = next_read++;
            samples = static_cast<uint32_t>(std::min<uint64_t>(piece, total - k * piece));
            pcm.resize(samples * channels);
            uint32_t got = 0;
            while (got < samples) {
                const uint32_t n = WavpackUnpackSamples(in.get(), pcm.data() + got * channels, samples - got);
                if (n == 0) break;
                got += n;
            }
            if (got != samples || WavpackGetNumErrors(in.get()) != 0) {
                damaged = true;
                return;
            }
        }

        Bytes blocks;
        if (k == 0) {
            first = open_encoder(format, first_blocks, &header);
            pack(first.get(), pcm, samples);
            blocks = std::exchange(first_blocks, {});
        } else {
            Bytes none;
            const Context encoder = open_encoder(format, blocks, &none);
            // a block of silence takes what libwavpack writes only at the start of a stream
            std::vector<int32_t> silence(kPrimer * channels);
            pack(encoder.get(), silence, kPrimer);
            blocks.clear();
            pack(encoder.get(), pcm, samples);
            set_block_index(blocks, k * piece);
        }

        const std::scoped_lock lock(write_mutex);
        done[k % round] = std::move(blocks);
        for (; next_written % round < done.size() && !done[next_written % round].empty(); ++next_written)
            write(std::exchange(done[next_written % round], {}));
    };
    for (uint64_t left = (total + piece - 1) / piece; left > 0 && !damaged; left -= done.size()) {
        done.assign(static_cast<std::size_t>(std::min(left, round)), {});
        run_parallel(done.size(), encode_next);
    }

    // reading past the audio also brings in the trailer and the MD5
    std::vector<int32_t> extra(channels);
    if (damaged || WavpackUnpackSamples(in.get(), extra.data(), 1) != 0) {
        out.reset();
        return leave_as_is(LogLevel::Warning, "Damaged WavPack (missing or unreadable blocks)");
    }

    Bytes trailer = take_wrapper(in.get());
    if (trailer.size() >= kMaxWrapper) {
        out.reset();
        return leave_as_is(LogLevel::Info, "WavPack with a trailer chisel can't read");
    }

    const auto check = [&](const int ok) {
        if (!ok) throw std::runtime_error(std::string("WavPack: ") + WavpackGetErrorMessage(first.get()));
    };
    if (options.preserve_metadata && !trailer.empty())
        check(WavpackAddWrapper(first.get(), trailer.data(), static_cast<uint32_t>(trailer.size())));
    if (std::array<unsigned char, 16> md5{}; with_md5 && WavpackGetMD5Sum(in.get(), md5.data()))
        check(WavpackStoreMD5Sum(first.get(), md5.data()));
    check(WavpackFlushSamples(first.get()));
    if (options.preserve_metadata) copy_tags(in.get(), first.get(), get_name());
    write(first_blocks);

    if (std::fclose(out.release()) != 0) throw std::runtime_error("WavPackProcessor: can't write " + output.string());

    // libwavpack reads past ID3v2 tags in front of the file but doesn't write them
    if (options.preserve_metadata) {
        if (const std::vector<uint8_t> id3 = AudioMetadataUtil::foreignId3v2Tags(input); !id3.empty()) {
            AudioMetadataUtil::writeWithHead(output, output, id3, 0);
        }
    }

    Logger::log(LogLevel::Debug, "Exiting recompress for " + output.string(), get_name());
}

std::optional<ExtractedContent> WavPackProcessor::prepare_extraction(const std::filesystem::path& input_path) {
    return AudioMetadataUtil::prepareCoverExtraction(input_path, "wavpack-processor", get_name());
}

std::filesystem::path WavPackProcessor::finalize_extraction(const ExtractedContent &content, const ProcessingOptions &) {
    return AudioMetadataUtil::finalizeCoverExtraction(content, get_name());
}

bool WavPackProcessor::raw_equal(const std::filesystem::path& a,
                                 const std::filesystem::path& b) const {
    // standalone .wvc correction files (passed through unchanged by recompress())
    // can't be decoded to PCM on their own; fall back to a byte compare
    if (is_correction_file(a) || is_correction_file(b)) {
        std::vector<uint8_t> bufA, bufB;
        if (!read_file(a, bufA) || !read_file(b, bufB)) return false;
        return bufA == bufB;
    }

    std::string error;
    const Context ca = open_source(a, error);
    const Context cb = open_source(b, error);
    if (!ca || !cb) return false;
    const Format fa(ca.get()), fb(cb.get());
    if (!fa.same_as(fb) || !(fb.mode & MODE_LOSSLESS)) return false;

    // the wrapper may be left out, never changed
    const auto same_wrapper = [&] {
        const Bytes wa = take_wrapper(ca.get()), wb = take_wrapper(cb.get());
        return wb.empty() || wa == wb;
    };
    if (!same_wrapper()) return false;

    constexpr uint32_t block = 16384;
    const auto channels = static_cast<std::size_t>(fa.config.num_channels);
    std::vector<int32_t> pa(block * channels), pb(block * channels);
    for (;;) {
        check_stop();
        const uint32_t na = WavpackUnpackSamples(ca.get(), pa.data(), block);
        const uint32_t nb = WavpackUnpackSamples(cb.get(), pb.data(), block);
        if (na != nb || !std::equal(pa.begin(), pa.begin() + static_cast<std::ptrdiff_t>(na * channels), pb.begin()))
            return false;
        if (na == 0) break;
    }
    if (WavpackGetNumErrors(cb.get()) != 0) return false;

    std::array<unsigned char, 16> ma{}, mb{};
    if (WavpackGetMD5Sum(cb.get(), mb.data()) && !(WavpackGetMD5Sum(ca.get(), ma.data()) && ma == mb)) return false;

    // the reads that found no more audio brought in the trailers
    return same_wrapper();
}

} // namespace chisel