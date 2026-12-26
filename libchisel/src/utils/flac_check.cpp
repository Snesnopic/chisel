//
// Created by Giuseppe Francione on 26/12/26.
//

#include "flac_check.hpp"
#include "../../include/audio_metadata_util.hpp"
#include <FLAC/stream_decoder.h>
#include <fstream>

namespace chisel::flac {

std::optional<std::string> input_problem(const std::filesystem::path& file) {
    struct Check {
        std::ifstream in;
        unsigned channels = 0;
        unsigned bps = 0;
        unsigned max_blocksize = 0;
        FLAC__uint64 declared = 0;
        FLAC__uint64 decoded = 0;
        std::string problem;
    } check;
    // libFLAC skips ID3v2 tags but not the zero padding some taggers put after them
    check.in.open(file, std::ios::binary);
    check.in.seekg(static_cast<std::streamoff>(AudioMetadataUtil::foreignId3v2Tags(file).size()));
    if (!check.in) return std::nullopt;

    FLAC__StreamDecoder* dec = FLAC__stream_decoder_new();
    if (!dec) return std::nullopt;
    FLAC__stream_decoder_set_md5_checking(dec, true);

    const auto read = [](const FLAC__StreamDecoder*, FLAC__byte buffer[], size_t* bytes,
                         void* data) -> FLAC__StreamDecoderReadStatus {
        auto& c = *static_cast<Check*>(data);
        c.in.read(reinterpret_cast<char*>(buffer), static_cast<std::streamsize>(*bytes));
        *bytes = static_cast<size_t>(c.in.gcount());
        return *bytes == 0 ? FLAC__STREAM_DECODER_READ_STATUS_END_OF_STREAM : FLAC__STREAM_DECODER_READ_STATUS_CONTINUE;
    };
    const auto write = [](const FLAC__StreamDecoder*, const FLAC__Frame* frame, const FLAC__int32* const[],
                          void* data) -> FLAC__StreamDecoderWriteStatus {
        auto& c = *static_cast<Check*>(data);
        if (frame->header.channels != c.channels) {
            c.problem = "a frame with " + std::to_string(frame->header.channels) + " channels, STREAMINFO declares "
                        + std::to_string(c.channels);
            return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
        }
        if (frame->header.bits_per_sample != c.bps) {
            c.problem = "a frame of " + std::to_string(frame->header.bits_per_sample) + " bits, STREAMINFO declares "
                        + std::to_string(c.bps);
            return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
        }
        if (frame->header.blocksize > c.max_blocksize) {
            c.problem = "a frame of " + std::to_string(frame->header.blocksize)
                        + " samples, STREAMINFO declares at most " + std::to_string(c.max_blocksize);
            return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
        }
        c.decoded += frame->header.blocksize;
        return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
    };
    const auto metadata = [](const FLAC__StreamDecoder*, const FLAC__StreamMetadata* md, void* data) {
        if (md->type != FLAC__METADATA_TYPE_STREAMINFO) return;
        auto& c = *static_cast<Check*>(data);
        c.channels = md->data.stream_info.channels;
        c.bps = md->data.stream_info.bits_per_sample;
        c.max_blocksize = md->data.stream_info.max_blocksize;
        c.declared = md->data.stream_info.total_samples;
    };
    const auto error = [](const FLAC__StreamDecoder*, const FLAC__StreamDecoderErrorStatus status, void* data) {
        auto& c = *static_cast<Check*>(data);
        if (c.problem.empty()) c.problem = std::string("decoder error ") + FLAC__StreamDecoderErrorStatusString[status];
    };

    if (FLAC__stream_decoder_init_stream(dec, read, nullptr, nullptr, nullptr, nullptr, write, metadata, error, &check)
        != FLAC__STREAM_DECODER_INIT_STATUS_OK) {
        FLAC__stream_decoder_delete(dec);
        return std::nullopt;
    }
    const bool decoded = FLAC__stream_decoder_process_until_end_of_stream(dec);
    const FLAC__StreamDecoderState state = FLAC__stream_decoder_get_state(dec);
    // false on an MD5 mismatch; libFLAC doesn't check an MD5 left unset
    const bool md5_ok = FLAC__stream_decoder_finish(dec);
    FLAC__stream_decoder_delete(dec);

    const auto damaged = [](const std::string& why) { return "Damaged FLAC data (" + why + ")"; };
    if (!check.problem.empty()) return damaged(check.problem);
    if (!decoded) return damaged(std::string("decoding stopped in state ") + FLAC__StreamDecoderStateString[state]);
    if (check.declared == 0) return std::string("No sample count in STREAMINFO");
    if (check.decoded != check.declared) {
        return damaged(std::to_string(check.decoded) + " samples, STREAMINFO declares " + std::to_string(check.declared));
    }
    if (!md5_ok) return damaged("audio doesn't match the MD5 in STREAMINFO");
    return std::nullopt;
}

} // namespace chisel::flac
