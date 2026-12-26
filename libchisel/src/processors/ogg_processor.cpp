//
// Created by Giuseppe Francione on 18/11/25.
//

#include "../../include/ogg_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/audio_metadata_util.hpp"
#include "../../include/file_utils.hpp"
#include <stdexcept>
#include <filesystem>
#include <cstdio>
#include <cstring>
#include <vector>
#include <fstream>
#include <algorithm>
#include <FLAC/all.h>
#include <ogg/ogg.h>
#include <rehuff_theora.hpp>
#include "../utils/audio_frames.hpp"
#include "../utils/flac_check.hpp"
#include "../utils/flac_config.hpp"
#include "../utils/flac_frames.hpp"
#include "../utils/ogg_writer.hpp"
#include "../utils/opus_pages.hpp"
#include "../utils/vorbis_reader.hpp"
#include <map>
#include <optional>
#include <utility>

#ifdef HAVE_OPTIVORBIS
extern "C" {
    int chisel_optimize_vorbis(const char* input, const char* output, int keep_comments);
}
#endif
namespace chisel {
namespace fs = std::filesystem;

namespace {
    /// Codecs an Ogg file carries, from a pass over its BOS pages.
    ///
    /// This replaces a pair of checks that only ever read page zero. That is
    /// enough for a plain audio file and wrong for a multiplexed one: the Ogg
    /// spec puts every stream's BOS page at the head of the file, in any order,
    /// so a file whose first BOS happens to be Vorbis can still carry video
    /// behind it, and handing that to OptiVorbis loses the video.
    struct OggCodecs {
        bool parsed = false;   ///< the file is Ogg at all
        int  streams = 0;      ///< BOS pages seen
        bool vorbis = false;
        bool opus = false;
        bool theora = false;
        bool flac = false;
        bool skeleton = false;
        bool unknown = false;  ///< a BOS whose codec we do not recognise
    };

    /// Walks the BOS pages at the head of an Ogg file and reports what is in it.
    ///
    /// Leaves the stream position where it found it. A file that does not parse
    /// comes back with parsed false, and callers should treat that as "do not
    /// touch it".
    OggCodecs scan_ogg_codecs(FILE* f) {
        OggCodecs codecs;
        if (f == nullptr) return codecs;

        const long start_pos = ftell(f);
        fseek(f, 0, SEEK_SET);

        // every BOS page sits at the head of the file, so this stops at the
        // first page that is not one. the cap is only there so a malformed file
        // cannot keep us here.
        for (int page = 0; page < 64; ++page) {
            unsigned char header[27];
            if (fread(header, 1, sizeof(header), f) != sizeof(header)) break;
            if (std::memcmp(header, "OggS", 4) != 0) break;
            if (header[4] != 0) break;  // an Ogg version we do not know

            codecs.parsed = true;

            const int num_segments = header[26];
            unsigned char segments[255];
            if (num_segments > 0 &&
                fread(segments, 1, static_cast<size_t>(num_segments), f)
                    != static_cast<size_t>(num_segments)) {
                break;
            }
            long body_len = 0;
            for (int i = 0; i < num_segments; ++i) body_len += segments[i];

            // the beginning-of-stream bit
            if ((header[5] & 0x02) == 0) break;
            codecs.streams++;

            unsigned char sig[8] = {};
            const size_t want = body_len < 8 ? static_cast<size_t>(body_len) : 8;
            if (want > 0 && fread(sig, 1, want, f) != want) break;

            if (want >= 7 && std::memcmp(sig, "\x01vorbis", 7) == 0) codecs.vorbis = true;
            else if (want >= 8 && std::memcmp(sig, "OpusHead", 8) == 0) codecs.opus = true;
            else if (want >= 7 && std::memcmp(sig, "\x80theora", 7) == 0) codecs.theora = true;
            else if (want >= 5 && std::memcmp(sig, "\x7f" "FLAC", 5) == 0) codecs.flac = true;
            else if (want >= 8 && std::memcmp(sig, "fishead", 7) == 0) codecs.skeleton = true;
            else codecs.unknown = true;

            // on to the next page
            if (fseek(f, body_len - static_cast<long>(want), SEEK_CUR) != 0) break;
        }

        fseek(f, start_pos, SEEK_SET);
        return codecs;
    }

    /// Hashes the payload of every logical stream except the Theora ones, keyed
    /// by serial number.
    ///
    /// rehuff_theora rewrites only the video and forwards the rest page for
    /// page, so those streams have to come out identical. Checking them here is
    /// what makes raw_equal complete for a multiplexed file: decode_digest
    /// covers the video, this covers everything around it.
    std::map<unsigned long, unsigned long long> hash_non_theora_streams(const fs::path& p) {
        std::map<unsigned long, unsigned long long> hashes;
        std::vector<unsigned long> theora_serials;
        FILE* f = fopen(p.string().c_str(), "rb");
        if (f == nullptr) return hashes;

        for (;;) {
            unsigned char header[27];
            if (fread(header, 1, sizeof(header), f) != sizeof(header)) break;
            if (std::memcmp(header, "OggS", 4) != 0) break;

            const unsigned long serial =
                static_cast<unsigned long>(header[14]) |
                static_cast<unsigned long>(header[15]) << 8 |
                static_cast<unsigned long>(header[16]) << 16 |
                static_cast<unsigned long>(header[17]) << 24;

            const int num_segments = header[26];
            unsigned char segments[255];
            if (num_segments > 0 &&
                fread(segments, 1, static_cast<size_t>(num_segments), f)
                    != static_cast<size_t>(num_segments)) {
                break;
            }
            long body_len = 0;
            for (int i = 0; i < num_segments; ++i) body_len += segments[i];

            std::vector<unsigned char> body(static_cast<size_t>(body_len));
            if (body_len > 0 &&
                fread(body.data(), 1, static_cast<size_t>(body_len), f)
                    != static_cast<size_t>(body_len)) {
                break;
            }

            if ((header[5] & 0x02) != 0 && body_len >= 7 &&
                std::memcmp(body.data(), "\x80theora", 7) == 0) {
                theora_serials.push_back(serial);
            }
            if (std::find(theora_serials.begin(), theora_serials.end(), serial)
                != theora_serials.end()) {
                continue;
            }

            // FNV-1a over the page payload
            unsigned long long h = hashes.count(serial) ? hashes[serial] : 1469598103934665603ULL;
            for (const unsigned char byte : body) {
                h ^= byte;
                h *= 1099511628211ULL;
            }
            hashes[serial] = h;
        }

        fclose(f);
        return hashes;
    }

    struct OggIO {
        FILE* f_in = nullptr;
    };

    FLAC__StreamDecoderReadStatus read_cb(const FLAC__StreamDecoder*, FLAC__byte buffer[], std::size_t *bytes, void *client_data) {
        const auto* io = static_cast<OggIO*>(client_data);
        if (*bytes > 0) {
            *bytes = fread(buffer, sizeof(FLAC__byte), *bytes, io->f_in);
            if (*bytes == 0 && ferror(io->f_in)) return FLAC__STREAM_DECODER_READ_STATUS_ABORT;
            if (*bytes == 0 && feof(io->f_in)) return FLAC__STREAM_DECODER_READ_STATUS_END_OF_STREAM;
            return FLAC__STREAM_DECODER_READ_STATUS_CONTINUE;
        }
        return FLAC__STREAM_DECODER_READ_STATUS_ABORT;
    }

    FLAC__StreamDecoderSeekStatus seek_cb(const FLAC__StreamDecoder*, const FLAC__uint64 absolute_byte_offset, void *client_data) {
        const auto* io = static_cast<OggIO*>(client_data);
        if (fseek(io->f_in, static_cast<long>(absolute_byte_offset), SEEK_SET) < 0) return FLAC__STREAM_DECODER_SEEK_STATUS_ERROR;
        return FLAC__STREAM_DECODER_SEEK_STATUS_OK;
    }

    FLAC__StreamDecoderTellStatus tell_cb(const FLAC__StreamDecoder*, FLAC__uint64 *absolute_byte_offset, void *client_data) {
        const auto* io = static_cast<OggIO*>(client_data);
        const long pos = ftell(io->f_in);
        if (pos < 0) return FLAC__STREAM_DECODER_TELL_STATUS_ERROR;
        *absolute_byte_offset = static_cast<FLAC__uint64>(pos);
        return FLAC__STREAM_DECODER_TELL_STATUS_OK;
    }

    FLAC__StreamDecoderLengthStatus length_cb(const FLAC__StreamDecoder*, FLAC__uint64 *stream_length, void *client_data) {
        const auto* io = static_cast<OggIO*>(client_data);
        const long curr = ftell(io->f_in);
        fseek(io->f_in, 0, SEEK_END);
        const long len = ftell(io->f_in);
        fseek(io->f_in, curr, SEEK_SET);
        if (len < 0) return FLAC__STREAM_DECODER_LENGTH_STATUS_ERROR;
        *stream_length = static_cast<FLAC__uint64>(len);
        return FLAC__STREAM_DECODER_LENGTH_STATUS_OK;
    }

    FLAC__bool eof_cb(const FLAC__StreamDecoder*, void *client_data) {
        const auto* io = static_cast<OggIO*>(client_data);
        return feof(io->f_in) ? true : false;
    }

    struct DecodeCtx : OggIO {
        std::vector<int32_t> pcm;
        unsigned channels = 0;
        unsigned bps = 0;
        unsigned sample_rate = 0;
    };

    FLAC__StreamDecoderWriteStatus raw_write_cb(const FLAC__StreamDecoder*, const FLAC__Frame* frame, const FLAC__int32* const buffer[], void* client_data) {
        auto* c = static_cast<DecodeCtx*>(client_data);
        if (c->channels == 0) {
            c->channels = frame->header.channels;
            c->bps = frame->header.bits_per_sample;
            c->sample_rate = frame->header.sample_rate;
        }

        const std::size_t n = frame->header.blocksize;
        for (std::size_t i = 0; i < n; ++i) {
            for (unsigned ch = 0; ch < frame->header.channels; ++ch) {
                c->pcm.push_back(buffer[ch][i]);
            }
        }
        return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
    }

    // the output is the input as it is
    void copy_as_is(const fs::path& input, const fs::path& output) {
        try {
            fs::copy_file(input, output, fs::copy_options::overwrite_existing);
        } catch (const fs::filesystem_error&) {
            throw std::runtime_error("OggProcessor: direct copy failed for " + input.string());
        }
    }

    struct TempFolder {
        TempFolder(const fs::path& input, const std::string_view name) : path(make_temp_dir_for(input, "ogg-flac")), name_(name) {}
        ~TempFolder() { cleanup_temp_dir(path, name_); }
        TempFolder(const TempFolder&) = delete;
        TempFolder& operator=(const TempFolder&) = delete;

        fs::path path;

    private:
        std::string_view name_;
    };

    /// The packets of a single-stream Ogg file, and the granule position at the end of each page.
    struct OggPackets {
        bool ok = false;
        bool whole_pages = false;   ///< ok, except for a packet without an end
        std::vector<std::vector<unsigned char>> packets;
        /// packets completed so far, and the page's granule position
        std::vector<std::pair<std::size_t, long long>> granules;
        std::size_t last_page = 0;  ///< where it begins
        bool ends = false;          ///< the last page says it's the last
        bool holes = false;         ///< pages are missing
        bool changed = false;       ///< a page doesn't match its checksum
        bool misplaced = false;     ///< a page's version is unknown, or its flags don't fit where it is
        bool shared = false;        ///< another logical stream comes next to this one or after it
        std::uint32_t serial = 0;
    };

    OggPackets read_packets(const fs::path& p) {
        OggPackets result;
        const std::vector<unsigned char> data = read_file(p);
        std::size_t pos = 0;
        std::optional<unsigned long> serial;
        unsigned long page_number = 0;
        std::vector<unsigned char> partial;
        while (pos + 27 <= data.size()) {
            if (std::memcmp(&data[pos], "OggS", 4) != 0) return result;
            const unsigned long page_serial = static_cast<unsigned long>(data[pos + 14]) |
                static_cast<unsigned long>(data[pos + 15]) << 8 | static_cast<unsigned long>(data[pos + 16]) << 16 |
                static_cast<unsigned long>(data[pos + 17]) << 24;
            // another logical stream or a chained link: not a single stream
            if (serial && *serial != page_serial) {
                result.shared = true;
                return result;
            }
            serial = page_serial;
            result.serial = static_cast<std::uint32_t>(page_serial);
            const unsigned long number = static_cast<unsigned long>(data[pos + 18]) | static_cast<unsigned long>(data[pos + 19]) << 8 |
                static_cast<unsigned long>(data[pos + 20]) << 16 | static_cast<unsigned long>(data[pos + 21]) << 24;
            if (!result.granules.empty() && number != page_number + 1) result.holes = true;
            page_number = number;
            const unsigned char flags = data[pos + 5];
            if (data[pos + 4] != 0 || result.ends || ((flags & ogg::kFirst) != 0) != (pos == 0) || ((flags & ogg::kContinued) != 0) != !partial.empty()) {
                result.misplaced = true;
            }
            result.last_page = pos;
            result.ends = (flags & ogg::kLast) != 0;
            long long granule = 0;
            for (int i = 7; i >= 0; --i) granule = granule << 8 | data[pos + 6 + static_cast<std::size_t>(i)];
            const std::size_t segments = data[pos + 26];
            std::size_t body = pos + 27 + segments;
            if (body > data.size()) return result;
            const std::size_t header = body;
            for (std::size_t i = 0; i < segments; ++i) {
                const std::size_t lacing = data[pos + 27 + i];
                if (body + lacing > data.size()) return result;
                partial.insert(partial.end(), data.begin() + static_cast<std::ptrdiff_t>(body),
                               data.begin() + static_cast<std::ptrdiff_t>(body + lacing));
                body += lacing;
                if (lacing < 255) result.packets.push_back(std::exchange(partial, {}));
            }
            result.granules.emplace_back(result.packets.size(), granule);
            std::vector<unsigned char> page(data.begin() + static_cast<std::ptrdiff_t>(pos), data.begin() + static_cast<std::ptrdiff_t>(body));
            ogg_page og{.header = page.data(), .header_len = static_cast<long>(header - pos), .body = page.data() + (header - pos),
                        .body_len = static_cast<long>(body - header)};
            ogg_page_checksum_set(&og);
            if (!std::equal(page.begin() + 22, page.begin() + 26, data.begin() + static_cast<std::ptrdiff_t>(pos) + 22)) result.changed = true;
            pos = body;
        }
        result.whole_pages = pos == data.size();
        result.ok = result.whole_pages && partial.empty();
        return result;
    }

    using Bytes = std::vector<unsigned char>;

    constexpr std::size_t kFlacMagic = 9;        // 0x7F "FLAC", version, number of header packets
    constexpr std::size_t kStreamInfo = 4 + 34;  // with the block's header

    std::size_t block_length(const Bytes& block) { return static_cast<std::size_t>(block[1]) << 16 | static_cast<std::size_t>(block[2]) << 8 | block[3]; }

    /// Whether every string of a VORBIS_COMMENT block is inside it.
    bool readable_comments(const Bytes& block) {
        std::size_t at = 4;
        const auto number = [&](std::uint32_t& n) {
            if (block.size() - at < 4) return false;
            n = static_cast<std::uint32_t>(block[at]) | static_cast<std::uint32_t>(block[at + 1]) << 8 |
                static_cast<std::uint32_t>(block[at + 2]) << 16 | static_cast<std::uint32_t>(block[at + 3]) << 24;
            at += 4;
            return true;
        };
        const auto text = [&] {
            std::uint32_t n = 0;
            if (!number(n) || block.size() - at < n) return false;
            at += n;
            return true;
        };
        std::uint32_t count = 0;
        if (!text() || !number(count)) return false;
        for (; count > 0; --count) {
            if (!text()) return false;
        }
        return true;
    }

    /// The one FLAC stream of an Ogg file.
    struct FlacStream {
        std::uint32_t serial = 0;
        Bytes stream_info;          ///< the block, header included
        std::vector<Bytes> blocks;  ///< the other metadata blocks, headers included
        std::vector<Bytes> frames;
        std::uint64_t samples = 0;
        std::uint32_t least = 0xFFFF, most = 0;  ///< samples in a frame
    };

    /// @param damage Set when something is missing or wrong, rather than only unusual.
    std::optional<FlacStream> read_flac(const fs::path& path, std::string& damage) {
        const auto broken = [&damage](std::string what) {
            damage = std::move(what);
            return std::nullopt;
        };
        OggPackets p = read_packets(path);
        if (p.shared) return std::nullopt;
        if (p.holes) return broken("missing pages");
        if (p.changed) return broken("wrong page checksum");
        if (p.misplaced) return broken("wrong page header");
        if (!p.ok || p.packets.empty()) return broken("it stops before its end");
        const Bytes& first = p.packets.front();
        if (first.size() != kFlacMagic + 4 + kStreamInfo || first[5] != 1 || std::memcmp(&first[kFlacMagic], "fLaC", 4) != 0) return std::nullopt;
        FlacStream s;
        s.serial = p.serial;
        s.stream_info.assign(first.begin() + kFlacMagic + 4, first.end());
        if ((s.stream_info[0] & 0x7F) != FLAC__METADATA_TYPE_STREAMINFO || block_length(s.stream_info) != kStreamInfo - 4) return broken("no STREAMINFO");
        std::size_t at = 1;
        for (bool last = (s.stream_info[0] & 0x80) != 0; !last; ++at) {
            if (at == p.packets.size() || p.packets[at].size() < 4 || p.packets[at].size() - 4 != block_length(p.packets[at])) {
                return broken("unreadable metadata blocks");
            }
            last = (p.packets[at][0] & 0x80) != 0;
            if ((p.packets[at][0] & 0x7F) == FLAC__METADATA_TYPE_VORBIS_COMMENT && !readable_comments(p.packets[at])) return broken("unreadable comments");
            s.blocks.push_back(std::move(p.packets[at]));
        }

        const std::size_t headers = at;
        if (headers == p.packets.size()) return broken("no audio frames");
        const std::uint32_t rate = read_be32(&s.stream_info[14]) >> 12;
        std::vector<std::uint64_t> clock(p.packets.size() + 1, 0);
        for (; at < p.packets.size(); ++at) {
            const Bytes& packet = p.packets[at];
            const auto h = flac::parse_frame_header(packet.data(), packet.size());
            if (!h) return broken("a packet that isn't a frame");
            if (h->number != (h->variable ? s.samples : at - headers)) {
                // recorded from the middle of a broadcast
                if (at == headers) return std::nullopt;
                return broken("missing frames");
            }
            if (h->sample_rate != 0 && h->sample_rate != rate) {
                return broken("a frame at " + std::to_string(h->sample_rate) + " Hz, STREAMINFO declares " + std::to_string(rate));
            }
            // only the last frame can be shorter than the others, and it doesn't count
            if (at + 1 < p.packets.size() || at == headers) s.least = std::min(s.least, h->block_size);
            s.most = std::max(s.most, h->block_size);
            if (!h->variable && s.least != s.most) return broken("frames of different sizes");
            s.samples += h->block_size;
            clock[at + 1] = s.samples;
        }
        // zero when the encoder couldn't tell
        const std::uint64_t declared = static_cast<std::uint64_t>(s.stream_info[17] & 0x0F) << 32 | read_be32(&s.stream_info[18]);
        if (declared != 0 && declared != s.samples) {
            return broken(std::to_string(s.samples) + " samples, STREAMINFO declares " + std::to_string(declared));
        }
        for (const auto& [packets, granule] : p.granules) {
            if (granule != -1 && packets > headers && granule != static_cast<long long>(clock[packets])) return std::nullopt;
        }
        s.frames.assign(std::make_move_iterator(p.packets.begin() + static_cast<std::ptrdiff_t>(headers)), std::make_move_iterator(p.packets.end()));
        return s;
    }

    Bytes native_flac(const FlacStream& s) {
        Bytes file = {'f', 'L', 'a', 'C'};
        file.insert(file.end(), s.stream_info.begin(), s.stream_info.end());
        file[4] = 0x80;
        write_be16(&file[8], static_cast<std::uint16_t>(std::max(s.least, 16u)));
        write_be16(&file[10], static_cast<std::uint16_t>(std::max(s.most, 16u)));
        file[21] = static_cast<unsigned char>((file[21] & 0xF0) | (s.samples >> 32 & 0x0F));
        write_be32(&file[22], static_cast<std::uint32_t>(s.samples));
        for (const Bytes& frame : s.frames) file.insert(file.end(), frame.begin(), frame.end());
        return file;
    }

    /// Takes the frames of a file without other metadata than STREAMINFO.
    bool take_native_flac(const Bytes& file, FlacStream& s) {
        constexpr std::size_t start = 4 + kStreamInfo;
        if (file.size() < start || (file[4] & 0x80) == 0) return false;
        s.stream_info.assign(file.begin() + 4, file.begin() + start);
        s.frames.clear();
        const auto decoder = AudioFrames::for_track("A_FLAC", Bytes(file.begin(), file.begin() + start));
        std::uint64_t samples = 0;
        for (std::size_t at = start; at < file.size();) {
            check_stop();
            const auto h = flac::parse_frame_header(&file[at], file.size() - at);
            const std::size_t size = h ? decoder->decode(&file[at], file.size() - at) : 0;
            if (size == 0) return false;
            s.frames.emplace_back(file.begin() + static_cast<std::ptrdiff_t>(at), file.begin() + static_cast<std::ptrdiff_t>(at + size));
            samples += h->block_size;
            at += size;
        }
        return samples == s.samples;
    }

    /// The stream in as few pages as its packets fit in.
    Bytes write_flac(const FlacStream& s) {
        ogg::Writer out(s.serial);
        const auto count = static_cast<std::uint16_t>(std::min<std::size_t>(s.blocks.size(), 0xFFFF));
        Bytes first = {0x7F, 'F', 'L', 'A', 'C', 1, 0, static_cast<unsigned char>(count >> 8), static_cast<unsigned char>(count), 'f', 'L', 'a', 'C'};
        first.insert(first.end(), s.stream_info.begin(), s.stream_info.end());
        first[kFlacMagic + 4] = 0;
        out.add(first);
        out.flush(0);
        const auto add = [&out](const Bytes& packet, const std::uint64_t clock) {
            if (!out.empty() && !out.fits(packet.size())) out.flush(static_cast<std::int64_t>(clock));
            out.add(packet);
        };
        for (std::size_t i = 0; i < s.blocks.size(); ++i) {
            Bytes block = s.blocks[i];
            block[0] = static_cast<unsigned char>((block[0] & 0x7F) | (i + 1 == s.blocks.size() ? 0x80 : 0));
            add(block, 0);
        }
        // the audio starts on a page of its own
        out.flush(0);
        std::uint64_t clock = 0;
        for (const Bytes& frame : s.frames) {
            add(frame, clock);
            clock += flac::parse_frame_header(frame.data(), frame.size())->block_size;
        }
        out.flush(static_cast<std::int64_t>(clock), true);
        return out.take();
    }

    void recompress_flac(const fs::path& input, const fs::path& output, const ProcessingOptions& options, const std::string_view name) {
        const auto leave = [&](const LogLevel level, const std::string& why) {
            Logger::log(level, why + ", left as is: " + input.string(), name);
            copy_as_is(input, output);
        };
        std::string damage;
        auto stream = read_flac(input, damage);
        if (!damage.empty()) return leave(LogLevel::Warning, "Damaged Ogg FLAC (" + damage + ")");
        if (!stream) return leave(LogLevel::Debug, "Ogg FLAC with other streams, or that doesn't start at zero");

        std::erase_if(stream->blocks, [&options](const Bytes& b) {
            const int type = b[0] & 0x7F;
            // without metadata the pictures stay, as in native FLAC files
            if (!options.preserve_metadata) return type != FLAC__METADATA_TYPE_PICTURE;
            return type == FLAC__METADATA_TYPE_PADDING || type == FLAC__METADATA_TYPE_SEEKTABLE;
        });
        // the mapping wants the comments, and wants them first
        const auto comments = [](const Bytes& b) { return (b[0] & 0x7F) == FLAC__METADATA_TYPE_VORBIS_COMMENT; };
        std::ranges::stable_partition(stream->blocks, comments);
        if (stream->blocks.empty() || !comments(stream->blocks.front())) {
            Bytes layout = AudioMetadataUtil::speakerLayoutBlock(input);
            stream->blocks.insert(stream->blocks.begin(), !layout.empty() ? std::move(layout) : Bytes{FLAC__METADATA_TYPE_VORBIS_COMMENT, 0, 0, 8, 0, 0, 0, 0, 0, 0, 0, 0});
        }

        const TempFolder folder(input, name);
        const fs::path source = folder.path / "stream.flac", result = folder.path / "smaller.flac";
        if (!write_file(source, native_flac(*stream))) throw std::runtime_error("OggProcessor: cannot write " + source.string());
        stream->frames.clear();
        flacoutcpp::Config cfg = flac_config(options);
        cfg.copy_metadata = false;
        std::string failure = "optimise failed";
        cfg.on_message = [&](const flacoutcpp::MessageLevel level, const std::string_view text) {
            if (level == flacoutcpp::MessageLevel::error) failure = text;
            Logger::log(level == flacoutcpp::MessageLevel::warning ? LogLevel::Warning : LogLevel::Debug, std::string(text), name);
        };
        if (!flacoutcpp::optimise(source.string(), result.string(), cfg)) {
            if (const auto problem = flac::input_problem(source)) return leave(LogLevel::Warning, *problem);
            throw std::runtime_error("flacoutcpp: " + failure);
        }
        if (!take_native_flac(read_file(result), *stream)) throw std::runtime_error("OggProcessor: unexpected frames from flacoutcpp");
        if (!write_file(output, write_flac(*stream))) throw std::runtime_error("OggProcessor: cannot write " + output.string());
    }

    /// The audio of two single-stream Opus files is the same when every packet but the comment header is, and
    /// each page ends at the same point in the audio
    bool opus_audio_equal(const fs::path& a, const fs::path& b) {
        const OggPackets pa = read_packets(a);
        const OggPackets pb = read_packets(b);
        if (!pa.ok || !pb.ok || pa.packets.size() != pb.packets.size() || pa.packets.size() < 2) return false;
        if (pa.packets[0] != pb.packets[0]) return false;
        if (!std::equal(pa.packets.begin() + 2, pa.packets.end(), pb.packets.begin() + 2)) return false;
        // the header pages hold no audio: their layout may change with the comments
        const auto audio = [](const OggPackets& p) {
            std::vector<std::pair<std::size_t, long long>> pages;
            for (const auto& page : p.granules) {
                if (page.first > 2) pages.push_back(page);
            }
            return pages;
        };
        return audio(pa) == audio(pb);
    }

    /// What a single-stream Vorbis file plays.
    struct VorbisSound {
        std::vector<unsigned char> identification;
        mkv::Digest audio;
        long long start = 0;     ///< when its first sample plays, below zero for those that are left out
        long long left_out = 0;  ///< samples at the end
        bool operator==(const VorbisSound&) const = default;
    };

    struct VorbisFile {
        VorbisSound sound;
        std::size_t last_page = 0;
        long long end = 0;       ///< the last page's position, if nothing were left out
    };

    std::optional<VorbisFile> read_vorbis(const fs::path& path) {
        OggPackets p = read_packets(path);
        if (!p.whole_pages || p.holes || p.packets.size() < 4) return std::nullopt;
        vorbis::Reader reader({.identification = p.packets[0], .comment = p.packets[1], .setup = p.packets[2]});
        VorbisFile file;
        file.sound.identification = std::move(p.packets[0]);
        file.last_page = p.last_page;
        std::size_t at = 3;
        long long samples = 0;
        std::optional<long long> clock;
        for (const auto& [packets, granule] : p.granules) {
            for (; at < packets; ++at) {
                const auto& packet = p.packets[at];
                if (!vorbis::Reader::skips(packet.data(), packet.size()) && !reader.add(packet.data(), packet.size(), file.sound.audio)) return std::nullopt;
            }
            if (packets <= 3 || granule == -1) continue;
            // decoders set their clock by every page, and only the last one can shorten what it plays
            const bool last = p.ends && packets == p.packets.size();
            const long long total = static_cast<long long>(reader.samples());
            file.end = clock.value_or(0) + total - std::exchange(samples, total);
            if (last) file.sound.left_out = std::max(0ll, file.end - granule);
            if (!clock && (!last || granule > file.end)) {
                file.sound.start = granule - file.end;
                file.end = granule;
            }
            clock = granule;
        }
        return file;
    }

#ifdef HAVE_OPTIVORBIS
    /// Moves the end of a file, which decoders stop playing at.
    void set_last_position(const fs::path& path, const std::size_t last_page, const long long position) {
        std::vector<unsigned char> page = read_file(path);
        page.erase(page.begin(), page.begin() + static_cast<std::ptrdiff_t>(last_page));
        for (unsigned i = 0; i < 8; ++i) page[6 + i] = static_cast<unsigned char>(static_cast<unsigned long long>(position) >> 8 * i);
        const long header = 27 + page[26];
        ogg_page og{.header = page.data(), .header_len = header, .body = page.data() + header, .body_len = static_cast<long>(page.size()) - header};
        ogg_page_checksum_set(&og);
        std::fstream out(path, std::ios::binary | std::ios::in | std::ios::out);
        out.seekp(static_cast<std::streamoff>(last_page));
        out.write(reinterpret_cast<const char*>(page.data()), static_cast<std::streamsize>(page.size()));
        out.close();
        if (!out) throw std::runtime_error("OggProcessor: can't write " + path.string());
    }
#endif

    bool files_byte_equal(const fs::path& a, const fs::path& b) {
        std::error_code ec_a, ec_b;
        const auto size_a = fs::file_size(a, ec_a);
        const auto size_b = fs::file_size(b, ec_b);
        if (ec_a || ec_b || size_a != size_b) return false;

        std::ifstream fa(a, std::ios::binary);
        std::ifstream fb(b, std::ios::binary);
        if (!fa || !fb) return false;

        return std::equal(std::istreambuf_iterator<char>(fa), std::istreambuf_iterator<char>(),
                          std::istreambuf_iterator<char>(fb));
    }

    std::vector<int32_t> decode_ogg_pcm(const fs::path& file, unsigned& sr, unsigned& ch, unsigned& bps) {
        FILE* f = chisel::open_file(file, "rb");
        if (f == nullptr) return {};

        FLAC__StreamDecoder* decoder = FLAC__stream_decoder_new();
        if (decoder == nullptr) {
            fclose(f);
            return {};
        }

        DecodeCtx ctx;
        ctx.f_in = f;

        auto error_cb_dummy = [](const FLAC__StreamDecoder*, FLAC__StreamDecoderErrorStatus, void*) {};

        bool is_flac = false;
        if (FLAC__stream_decoder_init_ogg_stream(decoder, read_cb, seek_cb, tell_cb, length_cb, eof_cb,
                                                 raw_write_cb, nullptr, error_cb_dummy, &ctx) == FLAC__STREAM_DECODER_INIT_STATUS_OK) {
            is_flac = true;
            FLAC__stream_decoder_process_until_end_of_stream(decoder);
        }

        FLAC__stream_decoder_finish(decoder);
        FLAC__stream_decoder_delete(decoder);
        fclose(f);

        if (!is_flac) return {};

        sr = ctx.sample_rate;
        ch = ctx.channels;
        bps = ctx.bps;
        return ctx.pcm;
    }

    /// True when a logical stream begins after the pages of another: a chained file.
    bool is_chained(FILE* f) {
        const long start_pos = ftell(f);
        fseek(f, 0, SEEK_SET);
        bool past_head = false;
        bool chained = false;
        unsigned char header[27];
        while (!chained && fread(header, 1, sizeof(header), f) == sizeof(header) &&
               std::memcmp(header, "OggS", 4) == 0) {
            if ((header[5] & 0x02) == 0) past_head = true;
            else chained = past_head;
            unsigned char segments[255];
            const int num_segments = header[26];
            if (num_segments > 0 &&
                fread(segments, 1, static_cast<size_t>(num_segments), f) != static_cast<size_t>(num_segments)) {
                break;
            }
            long body_len = 0;
            for (int i = 0; i < num_segments; ++i) body_len += segments[i];
            if (fseek(f, body_len, SEEK_CUR) != 0) break;
        }
        fseek(f, start_pos, SEEK_SET);
        return chained;
    }

} // namespace

void OggProcessor::recompress(const fs::path& input,
                              const fs::path& output, const ProcessingOptions &options) {
    Logger::log(LogLevel::Debug, "Entering recompress for " + input.string(), get_name());

    FILE* f_in = chisel::open_file(input, "rb");
    if (f_in == nullptr) throw std::runtime_error("OggProcessor: cannot open input");

    const OggCodecs codecs = scan_ogg_codecs(f_in);

    // theora comes first: an Ogg video usually carries a Vorbis track as well,
    // and rehuff_theora is the one branch that keeps both. It re-derives the
    // huffman tables of the video and forwards every other logical stream
    // untouched, page for page.
    if (codecs.theora) {
        FILE* f_out = chisel::open_file(output, "wb");
        if (f_out == nullptr) {
            fclose(f_in);
            throw std::runtime_error("OggProcessor: cannot open output");
        }
        const rehuff_theora::Status st =
            rehuff_theora::recompress(f_in, f_out, rehuff_theora::Options{});
        const bool write_error = std::ferror(f_out) != 0;
        const bool written = fclose(f_out) == 0 && !write_error;
        fclose(f_in);
        if (!written) {
            std::error_code ec;
            fs::remove(output, ec);
            throw std::runtime_error("OggProcessor: can't write " + output.string());
        }
        if (st != rehuff_theora::Status::ok) {
            const std::string msg = "rehuff_theora failed with status " +
                std::to_string(static_cast<int>(st)) + " for " + input.string();
            Logger::log(LogLevel::Error, msg, get_name());
            throw std::runtime_error(msg);
        }
        // nothing to write means no page of the input was readable
        if (std::error_code ec; fs::file_size(output, ec) == 0 && !ec) {
            Logger::log(LogLevel::Warning, "Damaged Ogg (no readable page), left as is: " + input.string(), get_name());
            copy_as_is(input, output);
            return;
        }
        Logger::log(LogLevel::Debug, "Exiting recompress for " + output.string(), get_name());
        return;
    }

    // check vorbis early to prevent flac decoder init failures
    if (codecs.vorbis) {
        const bool chained = is_chained(f_in);
        fclose(f_in);

        // OptiVorbis gives every link codebooks of its own, which ffmpeg can't switch to at a link boundary
        if (chained) {
            Logger::log(LogLevel::Debug, "Chained Ogg, left as is: " + input.string(), get_name());
            copy_as_is(input, output);
            return;
        }

        // OptiVorbis rewrites the whole container and keeps only the Vorbis
        // stream: fed a multiplexed file it exits successfully having thrown the
        // other streams away. Measured on a Theora+Vorbis+Skeleton file, 20.6 MB
        // in and 3.5 MB of audio out. So it only gets files that are nothing but
        // Vorbis.
        if (codecs.streams != 1) {
            Logger::log(LogLevel::Warning,
                        "Multiplexed Ogg carrying Vorbis; OptiVorbis would discard the other "
                        "streams, falling back to direct copy for " + input.string(),
                        get_name());
            try {
                fs::copy_file(input, output, fs::copy_options::overwrite_existing);
            } catch (const fs::filesystem_error&) {
                throw std::runtime_error("OggProcessor: direct copy for multiplexed Ogg failed");
            }
            Logger::log(LogLevel::Debug, "Exiting recompress for " + output.string(), get_name());
            return;
        }

#ifdef HAVE_OPTIVORBIS
        const auto original = read_vorbis(input);
        if (!original) {
            Logger::log(LogLevel::Warning, "Damaged Ogg Vorbis, left as is: " + input.string(), get_name());
            copy_as_is(input, output);
            return;
        }
        const std::string input_str = input.string();
        const std::string output_str = output.string();

        const int result = chisel_optimize_vorbis(input_str.c_str(), output_str.c_str(), options.preserve_metadata ? 1 : 0);
        // the bridge tells damage (-6) and a valid feature OptiVorbis can't rewrite (-7) from I/O errors
        if (result == -6 || result == -7) {
            Logger::log(result == -6 ? LogLevel::Warning : LogLevel::Info,
                        std::string(result == -6 ? "Damaged Ogg Vorbis" : "Vorbis stream OptiVorbis can't rewrite") +
                        ", left as is: " + input.string(), get_name());
            copy_as_is(input, output);
            return;
        }
        if (result != 0) {
            const std::string msg = "Optivorbis failed with error code: " + std::to_string(result);
            Logger::log(LogLevel::Error, msg, get_name());
            throw std::runtime_error(msg);
        }
        const auto done = read_vorbis(output);
        if (done && done->sound.start != original->sound.start) {
            // a file of one page can't say that its beginning is left out
            Logger::log(LogLevel::Info, "Short Vorbis stream that doesn't start at zero, left as is: " + input.string(), get_name());
            copy_as_is(input, output);
            return;
        }
        // OptiVorbis sets the pages' clocks right, but the last page counts from the clock before it
        if (done && done->sound.left_out != original->sound.left_out) {
            set_last_position(output, done->last_page, done->end - original->sound.left_out);
        }
#endif
        Logger::log(LogLevel::Debug, "Exiting recompress for " + output.string(), get_name());
        return;
    }

    // opus packets stay as they are: only the pages around them, and the comments, can take less room
    if (codecs.opus) {
        const bool chained = is_chained(f_in);
        fclose(f_in);
        try {
            fs::copy_file(input, output, fs::copy_options::overwrite_existing);
        } catch (const fs::filesystem_error&) {
            throw std::runtime_error("OggProcessor: direct copy for Opus failed");
        }
        if (codecs.streams != 1 || chained) {
            Logger::log(LogLevel::Debug, "Opus with other streams, left as is: " + input.string(), get_name());
            return;
        }
        std::string damage;
        if (!opus::read(read_file(input), &damage)) {
            Logger::log(damage.empty() ? LogLevel::Debug : LogLevel::Warning, damage.empty() ? "Unusual Opus pages, not written again: " + input.string() :
                        "Damaged Ogg Opus (" + damage + "), left as is: " + input.string(), get_name());
        }
        // TagLib edits the first logical stream only
        if (!options.preserve_metadata && !AudioMetadataUtil::removeTextTags(output)) {
            throw std::runtime_error("OggProcessor: cannot remove the Opus comments");
        }
        const std::vector<std::uint8_t> file = read_file(output);
        const auto stream = opus::read(file);
        const auto packed = stream ? opus::write(*stream) : std::nullopt;
        if (packed && packed->size() < file.size() && !write_file(output, *packed)) {
            throw std::runtime_error("OggProcessor: cannot write " + output.string());
        }
        Logger::log(LogLevel::Debug, "Exiting recompress for " + output.string(), get_name());
        return;
    }

    // Speex and the other codecs have no recompressor here
    if (!codecs.flac) {
        fclose(f_in);
        Logger::log(LogLevel::Debug, "No FLAC stream, left as is: " + input.string(), get_name());
        copy_as_is(input, output);
        return;
    }

    fclose(f_in);
    recompress_flac(input, output, options, get_name());
    Logger::log(LogLevel::Debug, "Exiting recompress for " + output.string(), get_name());
}

std::optional<ExtractedContent> OggProcessor::prepare_extraction(const fs::path& input_path) {
    return AudioMetadataUtil::prepareCoverExtraction(input_path, "ogg-processor", get_name());
}

std::filesystem::path OggProcessor::finalize_extraction(const ExtractedContent &content, const ProcessingOptions &) {
    return AudioMetadataUtil::finalizeCoverExtraction(content, get_name());
}

bool OggProcessor::raw_equal(const fs::path& a, const fs::path& b) const {
    unsigned ra, ca, bpsa;
    unsigned rb, cb, bpsb;

    const auto pcmA = decode_ogg_pcm(a, ra, ca, bpsa);
    const auto pcmB = decode_ogg_pcm(b, rb, cb, bpsb);

    if (!pcmA.empty() && !pcmB.empty()) {
        if (ra != rb || ca != cb || bpsa != bpsb) return false;
        return pcmA == pcmB;
    }

    if (!pcmA.empty() || !pcmB.empty()) {
        return false;
    }

    // neither file decoded as ogg-flac: check the actual stream type of each
    FILE* fA = fopen(a.string().c_str(), "rb");
    FILE* fB = fopen(b.string().c_str(), "rb");

    const OggCodecs codecs_a = scan_ogg_codecs(fA);
    const OggCodecs codecs_b = scan_ogg_codecs(fB);

    if (fA != nullptr) fclose(fA);
    if (fB != nullptr) fclose(fB);

    // video: decode both and compare the pictures, then check that everything
    // wrapped around the video came through untouched
    if (codecs_a.theora || codecs_b.theora) {
        if (codecs_a.theora != codecs_b.theora) return false;
        if (codecs_a.streams != codecs_b.streams) return false;

        FILE* va = fopen(a.string().c_str(), "rb");
        FILE* vb = fopen(b.string().c_str(), "rb");
        if (va == nullptr || vb == nullptr) {
            if (va != nullptr) fclose(va);
            if (vb != nullptr) fclose(vb);
            return false;
        }
        rehuff_theora::VideoDigest digest_a;
        rehuff_theora::VideoDigest digest_b;
        const rehuff_theora::Status sa = rehuff_theora::decode_digest(va, digest_a);
        const rehuff_theora::Status sb = rehuff_theora::decode_digest(vb, digest_b);
        fclose(va);
        fclose(vb);
        if (sa != rehuff_theora::Status::ok || sb != rehuff_theora::Status::ok) return false;
        if (!(digest_a == digest_b)) return false;

        return hash_non_theora_streams(a) == hash_non_theora_streams(b);
    }

    if (codecs_a.opus && codecs_b.opus) {
        if (files_byte_equal(a, b)) return true;
        const auto sa = opus::read(read_file(a)), sb = opus::read(read_file(b));
        return sa && sb ? sa->plays_like(*sb) : opus_audio_equal(a, b);
    }

    if (codecs_a.vorbis && codecs_b.vorbis) {
        if (codecs_a.streams == 1 && codecs_b.streams == 1) {
            if (files_byte_equal(a, b)) return true;
            const auto file = read_vorbis(a);
            const auto other = file ? read_vorbis(b) : std::nullopt;
            return other && file->sound == other->sound;
        }
        // a multiplexed file was copied rather than optimised, so it has to be
        // untouched. trusting OptiVorbis here would be trusting it about streams
        // it does not even keep.
        return files_byte_equal(a, b);
    }

    return false;
}

} // namespace chisel