//
// Created by Giuseppe Francione on 24/12/26.
//

#include "audio_frames.hpp"
#include "vorbis_reader.hpp"
#include "../../../third_party/alacout/src/alac_codec.hpp"
#include <FLAC/stream_decoder.h>
#include <minimp3.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <stdexcept>

namespace chisel {

namespace {

class FlacFrames final : public AudioFrames {
public:
    explicit FlacFrames(const std::vector<std::uint8_t>& header) : decoder_(FLAC__stream_decoder_new(), &FLAC__stream_decoder_delete) {
        if (!decoder_) throw std::runtime_error("can't create a FLAC decoder");
        data_ = header.data();
        size_ = header.size();
        ready_ = FLAC__stream_decoder_init_stream(decoder_.get(), read, nullptr, tell, nullptr, nullptr, write, nullptr, error, this) ==
                     FLAC__STREAM_DECODER_INIT_STATUS_OK &&
                 FLAC__stream_decoder_process_until_end_of_metadata(decoder_.get()) && !failed_;
    }

    std::size_t decode(const std::uint8_t* p, const std::size_t n) override {
        // every frame is on its own: nothing read ahead, and no silence for a gap in the numbers
        if (!ready_ || !FLAC__stream_decoder_flush(decoder_.get())) return 0;
        data_ = p;
        size_ = n;
        at_ = 0;
        written_ = false;
        failed_ = false;
        FLAC__uint64 end = 0;
        if (!FLAC__stream_decoder_process_single(decoder_.get()) || failed_ || !written_ ||
            !FLAC__stream_decoder_get_decode_position(decoder_.get(), &end)) {
            return 0;
        }
        return static_cast<std::size_t>(end);
    }

private:
    static FLAC__StreamDecoderReadStatus read(const FLAC__StreamDecoder*, FLAC__byte buffer[], std::size_t* bytes, void* self) {
        auto& f = *static_cast<FlacFrames*>(self);
        *bytes = std::min(*bytes, f.size_ - f.at_);
        if (*bytes == 0) return FLAC__STREAM_DECODER_READ_STATUS_END_OF_STREAM;
        std::memcpy(buffer, f.data_ + f.at_, *bytes);
        f.at_ += *bytes;
        return FLAC__STREAM_DECODER_READ_STATUS_CONTINUE;
    }

    static FLAC__StreamDecoderTellStatus tell(const FLAC__StreamDecoder*, FLAC__uint64* offset, void* self) {
        *offset = static_cast<FlacFrames*>(self)->at_;
        return FLAC__STREAM_DECODER_TELL_STATUS_OK;
    }

    static FLAC__StreamDecoderWriteStatus write(const FLAC__StreamDecoder*, const FLAC__Frame* frame, const FLAC__int32* const buffer[], void* self) {
        auto& f = *static_cast<FlacFrames*>(self);
        const auto& h = frame->header;
        for (const std::uint32_t v : {h.blocksize, h.sample_rate, h.channels, h.bits_per_sample}) f.audio_.add_number(v);
        for (unsigned c = 0; c < h.channels; ++c) {
            f.audio_.add(reinterpret_cast<const std::uint8_t*>(buffer[c]), h.blocksize * sizeof(FLAC__int32));
        }
        Stream& s = f.stream_;
        s.digests.resize(1 + FLAC__MAX_CHANNELS);
        if (const std::array format{h.sample_rate, h.channels, h.bits_per_sample}; format != f.format_) {
            f.format_ = format;
            s.digests[0].add_number(s.samples);
            for (const std::uint32_t v : format) s.digests[0].add_number(v);
        }
        for (unsigned c = 0; c < h.channels; ++c) {
            s.digests[1 + c].add(reinterpret_cast<const std::uint8_t*>(buffer[c]), h.blocksize * sizeof(FLAC__int32));
        }
        s.samples += h.blocksize;
        f.written_ = true;
        return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
    }

    static void error(const FLAC__StreamDecoder*, FLAC__StreamDecoderErrorStatus, void* self) { static_cast<FlacFrames*>(self)->failed_ = true; }

    std::unique_ptr<FLAC__StreamDecoder, decltype(&FLAC__stream_decoder_delete)> decoder_;
    const std::uint8_t* data_ = nullptr;
    std::size_t size_ = 0;
    std::size_t at_ = 0;
    bool ready_ = false;
    bool written_ = false;
    bool failed_ = false;
    std::array<std::uint32_t, 3> format_{};
};

class Mp3Frames final : public AudioFrames {
public:
    Mp3Frames() { mp3dec_init(&decoder_); }

    std::size_t decode(const std::uint8_t* p, const std::size_t n) override {
        std::array<mp3d_sample_t, MINIMP3_MAX_SAMPLES_PER_FRAME> pcm{};
        mp3dec_frame_info_t info{};
        // a frame that borrows bits from others that aren't there gives no samples, and still counts
        const int samples = mp3dec_decode_frame(&decoder_, p, static_cast<int>(n), pcm.data(), &info);
        if (info.frame_bytes <= 0 || info.frame_offset != 0) return 0;
        for (const int v : {samples, info.hz, info.channels, info.layer}) audio_.add_number(static_cast<std::uint64_t>(v));
        audio_.add(reinterpret_cast<const std::uint8_t*>(pcm.data()),
                   static_cast<std::size_t>(samples) * static_cast<std::size_t>(info.channels) * sizeof(mp3d_sample_t));
        return static_cast<std::size_t>(info.frame_bytes);
    }

private:
    mp3dec_t decoder_{};
};

class AlacFrames final : public AudioFrames {
public:
    explicit AlacFrames(const std::vector<std::uint8_t>& cookie) : ready_(alacout::detail::parse_cookie(cookie.data(), cookie.size(), cookie_)) {}

    std::size_t decode(const std::uint8_t* p, const std::size_t n) override {
        alacout::detail::Packet packet;
        if (!ready_ || alacout::detail::decode_packet(cookie_, p, n, packet) != alacout::detail::DecodeStatus::ok) return 0;
        audio_.add_number(packet.samples);
        for (const auto& element : packet.elements) {
            audio_.add_number(element.params.tag);
            audio_.add_number(element.params.instance);
            for (unsigned c = 0; c < element.params.channels(); ++c) {
                audio_.add(reinterpret_cast<const std::uint8_t*>(element.pcm[c].data()), element.pcm[c].size() * sizeof(std::int32_t));
            }
        }
        return n;
    }

private:
    alacout::detail::Cookie cookie_;
    bool ready_;
};

class VorbisFrames final : public AudioFrames {
public:
    explicit VorbisFrames(const vorbis::Headers& headers) : reader_(headers) {}

    std::size_t decode(const std::uint8_t* p, const std::size_t n) override { return reader_.add(p, n, audio_) ? n : 0; }

private:
    vorbis::Reader reader_;
};

} // namespace

std::unique_ptr<AudioFrames> AudioFrames::for_track(const std::string_view codec, const std::vector<std::uint8_t>& codec_private) {
    if (codec == "A_FLAC") return std::make_unique<FlacFrames>(codec_private);
    if (codec == "A_MPEG/L3") return std::make_unique<Mp3Frames>();
    if (codec == "A_ALAC") return std::make_unique<AlacFrames>(codec_private);
    if (codec == "A_VORBIS") {
        if (const auto headers = vorbis::split_headers(codec_private)) return std::make_unique<VorbisFrames>(*headers);
    }
    return nullptr;
}

} // namespace chisel
