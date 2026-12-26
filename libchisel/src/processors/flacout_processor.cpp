//
// Created by Giuseppe Francione on 10/08/26.
//

#include "../../include/flacout_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/audio_metadata_util.hpp"
#include "../../include/random_utils.hpp"
#include "../utils/flac_check.hpp"
#include "../utils/flac_config.hpp"
#include <flacoutcpp.hpp>
#include <FLAC/all.h>
#include <algorithm>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace chisel {

namespace {

// the whole stream as interleaved samples, for raw_equal
std::vector<int32_t> decode_flac_pcm(const std::filesystem::path& file,
                                     unsigned& sample_rate,
                                     unsigned& channels,
                                     unsigned& bps) {
    FLAC__StreamDecoder* dec = FLAC__stream_decoder_new();
    if (!dec) throw std::runtime_error("Cannot create FLAC decoder");

    std::vector<int32_t> pcm;
    struct Context {
        std::vector<int32_t>* pcm;
        unsigned channels{};
        unsigned bps{};
        bool failed{false};
    } ctx;
    ctx.pcm = &pcm;

    auto write_cb = [](const FLAC__StreamDecoder*,
                       const FLAC__Frame* frame,
                       const FLAC__int32* const buffer[],
                       void* client_data) -> FLAC__StreamDecoderWriteStatus {
        const auto* c = static_cast<Context*>(client_data);
        const std::size_t n = frame->header.blocksize;
        for (std::size_t i = 0; i < n; ++i) {
            for (unsigned ch = 0; ch < frame->header.channels; ++ch) {
                c->pcm->push_back(buffer[ch][i]);
            }
        }
        return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
    };

    auto metadata_cb = [](const FLAC__StreamDecoder*,
                          const FLAC__StreamMetadata* md,
                          void* client_data) {
        if (md->type == FLAC__METADATA_TYPE_STREAMINFO) {
            auto* c = static_cast<Context*>(client_data);
            c->channels = md->data.stream_info.channels;
            c->bps      = md->data.stream_info.bits_per_sample;
        }
    };

    auto error_cb = [](const FLAC__StreamDecoder*,
                       FLAC__StreamDecoderErrorStatus,
                       void*) {};

    if (FLAC__stream_decoder_init_file(dec,
                                       file.string().c_str(),
                                       write_cb,
                                       metadata_cb,
                                       error_cb,
                                       &ctx) != FLAC__STREAM_DECODER_INIT_STATUS_OK) {
        FLAC__stream_decoder_delete(dec);
        throw std::runtime_error("FLAC decoder init failed");
    }

    if (!FLAC__stream_decoder_process_until_end_of_stream(dec)) {
        FLAC__stream_decoder_delete(dec);
        throw std::runtime_error("FLAC decode failed");
    }

    sample_rate = FLAC__stream_decoder_get_sample_rate(dec);
    channels    = ctx.channels;
    bps         = ctx.bps;

    FLAC__stream_decoder_delete(dec);
    return pcm;
}

} // namespace

void FlacoutProcessor::recompress(const std::filesystem::path &input,
                                  const std::filesystem::path &output, const ProcessingOptions &options) {
    Logger::log(LogLevel::Debug, "Entering recompress for " + input.string(), get_name());

    flacoutcpp::Config cfg = flac_config(options);
    cfg.copy_metadata = options.preserve_metadata;
    // only ever called on this thread
    std::vector<std::string> errors;
    cfg.on_message = [&](const flacoutcpp::MessageLevel level, const std::string_view text) {
        if (level == flacoutcpp::MessageLevel::error) errors.emplace_back(text);
        Logger::log(level == flacoutcpp::MessageLevel::warning ? LogLevel::Warning : LogLevel::Debug,
                    std::string(text), get_name());
    };
    if (!flacoutcpp::optimise(input.string(), output.string(), cfg)) {
        // flacoutcpp refuses what flac --test rejects, rather than write libFLAC's guesses for the damaged frames
        if (const auto problem = flac::input_problem(input)) {
            Logger::log(LogLevel::Warning, *problem + ", left as is: " + input.string(), get_name());
            std::filesystem::copy_file(input, output, std::filesystem::copy_options::overwrite_existing);
            return;
        }
        const std::string cause = errors.empty() ? std::string("optimise failed") : errors.back();
        Logger::log(LogLevel::Error, "flacoutcpp: " + cause, get_name());
        throw std::runtime_error("flacoutcpp: " + cause);
    }

    // which speaker each channel is for isn't a detail to drop
    if (const auto layout = options.preserve_metadata ? std::vector<uint8_t>{} : AudioMetadataUtil::speakerLayoutBlock(input); !layout.empty()) {
        std::vector<uint8_t> head(4 + 38);  // "fLaC" and STREAMINFO, all that flacoutcpp wrote before the frames
        std::ifstream(output, std::ios::binary).read(reinterpret_cast<char*>(head.data()), static_cast<std::streamsize>(head.size()));
        const std::size_t size = head.size();
        head[4] &= 0x7F;
        head.insert(head.end(), layout.begin(), layout.end());
        head[size] |= 0x80;
        AudioMetadataUtil::writeWithHead(output, output, head, size);
    }

    Logger::log(LogLevel::Debug, "Exiting recompress for " + output.string(), get_name());
}

std::optional<ExtractedContent> FlacoutProcessor::prepare_extraction(const std::filesystem::path& input_path) {
    return AudioMetadataUtil::prepareCoverExtraction(input_path, "flacout-processor", get_name());
}

std::filesystem::path FlacoutProcessor::finalize_extraction(const ExtractedContent &content, const ProcessingOptions &) {
    return AudioMetadataUtil::finalizeCoverExtraction(content, get_name());
}

bool FlacoutProcessor::raw_equal(const std::filesystem::path& a,
                                 const std::filesystem::path& b) const {
    // libFLAC doesn't find the stream behind ID3v2 tags followed by zero padding: decode it without them
    const auto decode = [](const std::filesystem::path& file, unsigned& rate, unsigned& channels, unsigned& bps) {
        const std::vector<uint8_t> id3 = AudioMetadataUtil::foreignId3v2Tags(file);
        if (id3.empty()) return decode_flac_pcm(file, rate, channels, bps);
        const std::filesystem::path stripped =
            std::filesystem::temp_directory_path() / ("flacout_raw_" + RandomUtils::random_suffix() + ".flac");
        AudioMetadataUtil::writeWithHead(file, stripped, {}, id3.size());
        std::vector<int32_t> pcm;
        try {
            pcm = decode_flac_pcm(stripped, rate, channels, bps);
        } catch (...) {
            std::error_code ec;
            std::filesystem::remove(stripped, ec);
            throw;
        }
        std::error_code ec;
        std::filesystem::remove(stripped, ec);
        return pcm;
    };
    unsigned ra, ca, bpsa;
    unsigned rb, cb, bpsb;
    const auto pcmA = decode(a, ra, ca, bpsa);
    const auto pcmB = decode(b, rb, cb, bpsb);

    if (ra != rb || ca != cb || bpsa != bpsb) return false;
    return pcmA == pcmB;
}

} // namespace chisel
