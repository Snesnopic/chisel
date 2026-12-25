//
// Created by Giuseppe Francione on 24/12/26.
//

#include "mkv_audio.hpp"
#include "aac_config.hpp"
#include "alac_config.hpp"
#include "audio_frames.hpp"
#include "flac_config.hpp"
#include "flac_frames.hpp"
#include "vorbis_stream.hpp"
#include "../../include/file_utils.hpp"
#include "../../include/logger.hpp"
#include "../../include/thread_pool.hpp"
#include "mp3_reader.hpp"
#include "packer.hpp"
#include <algorithm>
#include <fstream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>

namespace chisel {

namespace fs = std::filesystem;

namespace {

using Bytes = std::vector<std::uint8_t>;

// flacoutcpp holds a chunk's samples in memory: this many are 256 MB
constexpr std::uint64_t kChunkSamples = 64ull << 20;
constexpr std::size_t kChunkPackets = 1024;  ///< ALAC or AAC packets worked on at a time
constexpr std::size_t kStreamInfo = 42;  ///< "fLaC", the STREAMINFO block's header and its data

struct AudioTrack {
    MkvTrackInfo info;
    std::vector<std::uint32_t> sizes;  ///< of the frames written to file
    fs::path file;
    std::ofstream out;
    std::uint64_t before = 0;
    std::uint64_t after = 0;
    bool given_up = false;

    // the chunk being gathered
    Bytes chunk;
    std::vector<std::uint32_t> chunk_sizes;
    std::vector<flac::FrameHeader> headers;
    std::uint64_t chunk_blocks = 0;
    std::unique_ptr<AudioFrames> chunk_audio;

    // a Vorbis track is read twice: all of it decides its codebooks
    vorbis::Headers headers_in;
    std::unique_ptr<vorbis::Optimizer> vorbis;
    std::unique_ptr<AudioFrames> vorbis_audio;

    void put(const std::uint8_t* p, const std::size_t n) {
        out.write(reinterpret_cast<const char*>(p), static_cast<std::streamsize>(n));
        if (!out) throw std::runtime_error("can't write " + file.string());
        sizes.push_back(static_cast<std::uint32_t>(n));
        after += n;
    }
};

Bytes file_bytes(const fs::path& path) {
    Bytes data(static_cast<std::size_t>(fs::file_size(path)));
    std::ifstream in(path, std::ios::binary);
    in.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()));
    if (!in) throw std::runtime_error("can't read " + path.string());
    return data;
}

bool is_flac_header(const Bytes& p) {
    return p.size() >= kStreamInfo && p[0] == 'f' && p[1] == 'L' && p[2] == 'a' && p[3] == 'C' && (p[4] & 0x7F) == 0 &&
           p[5] == 0 && p[6] == 0 && p[7] == 34;
}

void put_big_endian(std::uint8_t* p, const std::uint64_t v, const unsigned n) {
    for (unsigned i = 0; i < n; ++i) p[i] = static_cast<std::uint8_t>(v >> (8 * (n - 1 - i)));
}

/**
 * @brief The header of a FLAC file holding @p samples of the track's audio in blocks of @p block_size.
 */
Bytes chunk_header(const Bytes& codec_private, const std::uint32_t block_size, const std::uint64_t samples) {
    Bytes h(codec_private.begin(), codec_private.begin() + kStreamInfo);
    h[4] = 0x80;
    put_big_endian(&h[8], block_size, 2);
    put_big_endian(&h[10], block_size, 2);
    // unknown frame sizes and MD5
    std::fill(h.begin() + 12, h.begin() + 18, std::uint8_t{0});
    h[21] = static_cast<std::uint8_t>((h[21] & 0xF0) | (samples >> 32 & 0x0F));
    put_big_endian(&h[22], samples, 4);
    std::fill(h.begin() + 26, h.end(), std::uint8_t{0});
    return h;
}

/// @brief The STREAMINFO of the track's new frames: only the smallest and largest frame can differ.
Bytes renewed_private(const AudioTrack& t) {
    Bytes p = t.info.codec_private;
    const auto [least, most] = std::ranges::minmax(t.sizes);
    if (p[12] | p[13] | p[14]) put_big_endian(&p[12], least, 3);
    if (p[15] | p[16] | p[17]) put_big_endian(&p[15], most, 3);
    return p;
}

} // namespace

struct MkvAudio::Impl {
    fs::path input;
    ProcessingOptions options;
    std::string tag;
    fs::path folder;
    std::map<std::uint64_t, AudioTrack> tracks;

    Impl(fs::path path, const ProcessingOptions& o, const std::string_view t) : input(std::move(path)), options(o), tag(t) {}
    ~Impl() {
        tracks.clear();
        if (!folder.empty()) cleanup_temp_dir(folder, tag);
    }

    AudioTrack& track_for(const MkvTrackInfo& info) {
        const auto [it, added] = tracks.try_emplace(info.number);
        AudioTrack& t = it->second;
        if (added) {
            if (folder.empty()) folder = make_temp_dir_for(input, "mkv-audio");
            t.info = info;
            t.file = folder / ("track_" + std::to_string(info.number) + (info.codec == "A_MPEG/L3" ? ".mp3" : ".frames"));
            t.out.open(t.file, std::ios::binary | std::ios::trunc);
            if (!t.out) throw std::runtime_error("can't write " + t.file.string());
            if (info.codec == "A_FLAC" && !is_flac_header(info.codec_private)) give_up(t, "no STREAMINFO");
            if (info.codec == "A_AAC" && !aac_rate_index(info.codec_private)) give_up(t, "it isn't plain AAC LC");
            if (info.codec == "A_VORBIS") open_vorbis(t);
        }
        return t;
    }

    void give_up(AudioTrack& t, const std::string& why) {
        Logger::log(LogLevel::Info, "Track " + std::to_string(t.info.number) + " (" + t.info.codec + ") left as is, " + why + ": " + input.string(), tag);
        t.given_up = true;
        t.chunk = {};
        t.chunk_sizes = {};
        t.headers = {};
        t.chunk_audio.reset();
        t.vorbis.reset();
        t.vorbis_audio.reset();
        t.out.close();
        std::error_code ec;
        fs::remove(t.file, ec);
    }

    void open_vorbis(AudioTrack& t) {
        const auto headers = vorbis::split_headers(t.info.codec_private);
        if (headers) t.vorbis = std::make_unique<vorbis::Optimizer>(*headers);
        if (!t.vorbis || !t.vorbis->ready()) return give_up(t, "OptiVorbis can't read its headers");
        t.headers_in = *headers;
        t.vorbis_audio = AudioFrames::for_track(t.info.codec, t.info.codec_private);
    }

    void add_vorbis(AudioTrack& t, const std::uint8_t* packet, const std::size_t size) {
        if (t.vorbis->analyze(packet, size) == vorbis::Optimizer::Kind::Invalid || t.vorbis_audio->decode(packet, size) != size) {
            return give_up(t, "it has a damaged packet");
        }
        t.put(packet, size);
    }

    /**
     * @brief Rewrites a whole Vorbis track, whose packets have all been analysed.
     * @return False when it can't be done.
     */
    bool pack_vorbis(AudioTrack& t) {
        t.out.close();
        if (!t.out) throw std::runtime_error("can't write " + t.file.string());
        const auto headers = t.vorbis->new_headers(t.headers_in);
        const Bytes codec_private = headers ? vorbis::join_headers(*headers) : Bytes{};
        const auto audio = headers ? AudioFrames::for_track(t.info.codec, codec_private) : nullptr;
        const std::vector<std::uint32_t> sizes = std::move(t.sizes);
        const fs::path source = t.file;
        t.sizes.clear();
        t.after = 0;
        t.file = folder / ("track_" + std::to_string(t.info.number) + "_new.frames");
        t.out.open(t.file, std::ios::binary | std::ios::trunc);
        bool same = audio != nullptr;
        {
            std::ifstream in(source, std::ios::binary);
            Bytes packet;
            for (std::size_t i = 0; i < sizes.size() && same; ++i) {
                check_stop();
                packet.resize(sizes[i]);
                if (!in.read(reinterpret_cast<char*>(packet.data()), static_cast<std::streamsize>(packet.size()))) throw std::runtime_error("can't read " + source.string());
                const auto fresh = t.vorbis->optimize(packet.data(), packet.size());
                same = fresh && audio->decode(fresh->data(), fresh->size()) == fresh->size();
                if (same) t.put(fresh->data(), fresh->size());
            }
        }
        std::error_code ec;
        fs::remove(source, ec);
        if (!same || audio->audio() != t.vorbis_audio->audio()) {
            give_up(t, "its audio wouldn't stay the same");
            return false;
        }
        t.out.close();
        if (!t.out) throw std::runtime_error("can't write " + t.file.string());
        t.before += t.info.codec_private.size();
        t.after += codec_private.size();
        t.info.codec_private = codec_private;
        return true;
    }

    void add_flac(AudioTrack& t, const std::uint8_t* frame, const std::size_t size) {
        const auto h = flac::parse_frame_header(frame, size);
        if (!h) return give_up(t, "it has a damaged frame");
        // written by an encoder that picks the size of every block, such as flacoutcpp
        if (h->variable) return give_up(t, "its blocks already vary in size");
        const unsigned channels = (t.info.codec_private[20] >> 1 & 7) + 1u;
        if (!t.headers.empty()) {
            const std::uint32_t block = t.headers.front().block_size;
            // only the last block of a stream can be shorter
            if (h->block_size > block || t.headers.back().block_size != block || (t.chunk_blocks + h->block_size) * channels > kChunkSamples) {
                encode_chunk(t);
            }
        }
        if (!t.chunk_audio) t.chunk_audio = AudioFrames::for_track(t.info.codec, t.info.codec_private);
        if (t.chunk_audio->decode(frame, size) != size) return give_up(t, "it has a damaged frame");
        t.headers.push_back(*h);
        t.chunk_blocks += h->block_size;
        t.chunk.insert(t.chunk.end(), frame, frame + size);
        t.chunk_sizes.push_back(static_cast<std::uint32_t>(size));
    }

    /**
     * @brief Writes the chunk's frames to the track's file, encoded again where that's smaller.
     */
    void encode_chunk(AudioTrack& t) {
        if (t.headers.empty()) return;
        const std::vector<Bytes> fresh = encode_flac(t);
        std::size_t at = 0;
        for (std::size_t i = 0; i < t.headers.size(); ++i) {
            const std::uint8_t* old = t.chunk.data() + at;
            const std::size_t size = t.chunk_sizes[i];
            if (!fresh.empty() && fresh[i].size() < size) t.put(fresh[i].data(), fresh[i].size());
            else t.put(old, size);
            at += size;
        }
        t.chunk.clear();
        t.chunk_sizes.clear();
        t.headers.clear();
        t.chunk_audio.reset();
        t.chunk_blocks = 0;
    }

    /**
     * @brief Encodes the chunk again.
     * @return A frame for each of its own, with the same number, or nothing when it can't be done.
     */
    std::vector<Bytes> encode_flac(const AudioTrack& t) {
        const std::uint32_t block = t.headers.front().block_size;
        // what flacoutcpp takes for a block size
        if (block % 16 != 0 || block < 16 || block > 65520) return {};

        const fs::path source = folder / ("chunk_" + std::to_string(t.info.number) + ".flac");
        const fs::path result = folder / ("chunk_" + std::to_string(t.info.number) + "_new.flac");
        const Bytes header = chunk_header(t.info.codec_private, block, t.chunk_blocks);
        {
            std::ofstream out(source, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(header.data()), static_cast<std::streamsize>(header.size()));
            std::size_t at = 0;
            for (std::size_t i = 0; i < t.headers.size(); ++i) {
                const Bytes frame = flac::renumber_frame(t.chunk.data() + at, t.chunk_sizes[i], t.headers[i], false, i);
                out.write(reinterpret_cast<const char*>(frame.data()), static_cast<std::streamsize>(frame.size()));
                at += t.chunk_sizes[i];
            }
            out.close();
            if (!out) throw std::runtime_error("can't write " + source.string());
        }

        flacoutcpp::Config cfg = flac_config(options);
        cfg.copy_metadata = false;
        cfg.reuse_frames = false;
        // the container says when each frame plays, so they keep their length
        cfg.dp_candidates = {block};
        cfg.on_message = [&](const flacoutcpp::MessageLevel level, const std::string_view text) {
            Logger::log(level == flacoutcpp::MessageLevel::error ? LogLevel::Warning : LogLevel::Debug, std::string(text), tag);
        };
        if (!flacoutcpp::optimise(source.string(), result.string(), cfg)) return {};

        const Bytes encoded = file_bytes(result);
        std::error_code ec;
        fs::remove(source, ec);
        fs::remove(result, ec);
        const auto audio = AudioFrames::for_track(t.info.codec, t.info.codec_private);
        std::vector<Bytes> frames;
        frames.reserve(t.headers.size());
        std::size_t at = kStreamInfo;
        for (std::size_t i = 0; i < t.headers.size(); ++i) {
            check_stop();
            const auto h = at < encoded.size() ? flac::parse_frame_header(encoded.data() + at, encoded.size() - at) : std::nullopt;
            const std::size_t size = h ? audio->decode(encoded.data() + at, encoded.size() - at) : 0;
            if (size == 0 || h->block_size != t.headers[i].block_size) return unusable(t);
            frames.push_back(flac::renumber_frame(encoded.data() + at, size, *h, false, t.headers[i].number));
            at += size;
        }
        if (at != encoded.size() || t.chunk_audio->audio() != audio->audio()) return unusable(t);
        return frames;
    }

    void add_packet(AudioTrack& t, const std::uint8_t* packet, const std::size_t size) {
        t.chunk.insert(t.chunk.end(), packet, packet + size);
        t.chunk_sizes.push_back(static_cast<std::uint32_t>(size));
        if (t.chunk_sizes.size() == kChunkPackets) encode_packets(t);
    }

    /**
     * @brief Writes the chunk's packets to the track's file, encoded again where that's smaller.
     */
    void encode_packets(AudioTrack& t) {
        std::vector<std::size_t> starts;
        starts.reserve(t.chunk_sizes.size());
        std::size_t at = 0;
        for (const std::uint32_t size : t.chunk_sizes) {
            starts.push_back(at);
            at += size;
        }
        if (t.info.codec == "A_AAC") {
            const aacpacker::Config cfg = aac_config(tag);
            const int rate = aac_rate_index(t.info.codec_private).value();
            std::vector<aacpacker::FrameResult> fresh(starts.size());
            // a frame aacpacker can't read comes back as it is
            run_parallel(starts.size(), [&](const std::size_t i) { fresh[i] = aacpacker::pack_frame(t.chunk.data() + starts[i], t.chunk_sizes[i], rate, cfg); });
            for (const auto& frame : fresh) t.put(frame.data.data(), frame.data.size());
        } else {
            const Bytes& cookie = t.info.codec_private;
            const alacout::Config cfg = alac_config(tag);
            std::vector<alacout::PacketResult> fresh(starts.size());
            run_parallel(starts.size(), [&](const std::size_t i) {
                fresh[i] = alacout::pack_packet(cookie.data(), cookie.size(), t.chunk.data() + starts[i], t.chunk_sizes[i], cfg);
            });
            // the verifier decodes a track whole or takes it as it is
            if (!std::ranges::all_of(fresh, &alacout::PacketResult::parsed)) return give_up(t, "it has a packet alacout doesn't know");
            for (const auto& packet : fresh) t.put(packet.data.data(), packet.data.size());
        }
        t.chunk.clear();
        t.chunk_sizes.clear();
    }

    std::vector<Bytes> unusable(const AudioTrack& t) const {
        Logger::log(LogLevel::Warning, "New frames of track " + std::to_string(t.info.number) + " don't match, some left as they were: " + input.string(), tag);
        return {};
    }

    static void check_stop() {
        if (const ThreadPool* pool = ThreadPool::current(); pool != nullptr && pool->stop_requested()) throw Interrupted{};
    }

    /**
     * @brief Repacks a whole MP3 track.
     * @return False when it can't be done or isn't worth it.
     */
    bool pack_mp3(AudioTrack& t) {
        t.out.close();
        if (!t.out) throw std::runtime_error("can't write " + t.file.string());
        const auto frame_sizes = [](const fs::path& file) {
            std::vector<std::uint32_t> sizes;
            mp3packer::Mp3Reader reader(file.string());
            std::size_t end = 0;
            while (const auto frame = reader.read_next_frame()) {
                if (frame->frame_offset != end) return std::vector<std::uint32_t>{};
                sizes.push_back(frame->header.bitrate.frame_size);
                end += sizes.back();
            }
            return end == reader.data().size() ? sizes : std::vector<std::uint32_t>{};
        };
        if (frame_sizes(t.file) != t.sizes) {
            give_up(t, "its blocks aren't one MP3 frame each");
            return false;
        }

        mp3packer::Packer packer;
        packer.recompress_huffman = true;
        packer.keep_crc = true;
        packer.preserve_xing = true;
        packer.refuse_damaged = true;
        packer.num_threads = 1;
        if (ThreadPool* pool = ThreadPool::current()) {
            packer.parallel_for = [pool](const std::size_t n, const std::function<void(std::size_t)>& body) { pool->parallel_for(n, body); };
        }
        const fs::path packed = folder / ("track_" + std::to_string(t.info.number) + "_new.mp3");
        packer.process(t.file.string(), packed.string());
        if (packer.damaged_frames > 0) {
            give_up(t, "it has damaged frames");
            return false;
        }

        const std::vector<std::uint32_t> sizes = frame_sizes(packed);
        const auto sound = [&](const fs::path& file, const std::vector<std::uint32_t>& frames) -> std::optional<mkv::Digest> {
            const Bytes data = file_bytes(file);
            const auto decoder = AudioFrames::for_track(t.info.codec, {});
            std::size_t at = 0;
            for (const std::uint32_t size : frames) {
                check_stop();
                if (decoder->decode(data.data() + at, size) != size) return std::nullopt;
                at += size;
            }
            return decoder->audio();
        };
        const auto was = sound(t.file, t.sizes);
        if (sizes.size() != t.sizes.size() || !was || was != sound(packed, sizes)) {
            give_up(t, "its audio wouldn't stay the same");
            return false;
        }
        t.after = fs::file_size(packed);
        t.sizes = sizes;
        std::error_code ec;
        fs::remove(t.file, ec);
        t.file = packed;
        return true;
    }
};

MkvAudio::MkvAudio(fs::path input, const ProcessingOptions& options, const std::string_view tag)
    : impl_(std::make_unique<Impl>(std::move(input), options, tag)) {}

MkvAudio::~MkvAudio() = default;

bool MkvAudio::wants(const MkvTrackInfo& track) {
    return track.codec == "A_FLAC" || track.codec == "A_ALAC" || track.codec == "A_AAC" || track.codec == "A_MPEG/L3" ||
           track.codec == "A_VORBIS";
}

void MkvAudio::add(const MkvTrackInfo& track, const std::uint8_t* frame, const std::size_t size) {
    AudioTrack& t = impl_->track_for(track);
    if (t.given_up) return;
    t.before += size;
    if (track.codec == "A_FLAC") impl_->add_flac(t, frame, size);
    else if (track.codec == "A_ALAC" || track.codec == "A_AAC") impl_->add_packet(t, frame, size);
    else if (track.codec == "A_VORBIS") impl_->add_vorbis(t, frame, size);
    else t.put(frame, size);
}

std::vector<MkvTrackFrames> MkvAudio::finish() {
    std::vector<MkvTrackFrames> smaller;
    for (auto& [number, t] : impl_->tracks) {
        if (t.given_up) continue;
        const bool flac = t.info.codec == "A_FLAC";
        if (flac || t.info.codec == "A_ALAC" || t.info.codec == "A_AAC") {
            if (flac) impl_->encode_chunk(t);
            else impl_->encode_packets(t);
            if (t.given_up) continue;
            t.out.close();
            if (!t.out) throw std::runtime_error("can't write " + t.file.string());
        } else if (!(t.info.codec == "A_VORBIS" ? impl_->pack_vorbis(t) : impl_->pack_mp3(t))) {
            continue;
        }
        Logger::log(LogLevel::Info, "Track " + std::to_string(number) + " (" + t.info.codec + "): " + std::to_string(t.before) + " -> " +
                    std::to_string(t.after) + " bytes", impl_->tag);
        if (t.after >= t.before) continue;
        smaller.push_back({.number = number, .codec_private = flac ? renewed_private(t) : t.info.codec_private, .file = t.file, .sizes = t.sizes});
    }
    return smaller;
}

} // namespace chisel
