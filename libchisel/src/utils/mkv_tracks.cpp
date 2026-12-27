//
// Created by Giuseppe Francione on 21/10/26.
//

#include "../../include/mkv_tracks.hpp"
#include "../../include/file_utils.hpp"
#include "../../include/thread_pool.hpp"
#include "aac_config.hpp"
#include "audio_frames.hpp"
#include "mkv_elements.hpp"
#include "vorbis_stream.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <cmath>
#include <optional>
#include <utility>
#include <vector>

namespace chisel {

using namespace mkv;

namespace {

/**
 * @brief The frames of an AAC track, kept in a file: what they hold can only be compared one by one.
 */
struct KeptFrames {
    fs::path path;
    std::ofstream out;
    std::vector<std::uint32_t> sizes;
    int rate_index = 0;
};

/**
 * @brief A folder for them, made when it's first needed.
 */
class KeptFolder {
public:
    explicit KeptFolder(fs::path source) : source_(std::move(source)) {}
    ~KeptFolder() {
        if (!path_.empty()) cleanup_temp_dir(path_, "MkvTracks");
    }
    KeptFolder(const KeptFolder&) = delete;
    KeptFolder& operator=(const KeptFolder&) = delete;

    fs::path next_file() {
        if (path_.empty()) path_ = make_temp_dir_for(source_, "mkv-verify");
        return path_ / std::to_string(files_++);
    }

private:
    fs::path source_;
    fs::path path_;
    int files_ = 0;
};

/**
 * @brief A track as declared, and a digest of every frame it holds, in order.
 */
struct Track {
    std::uint64_t uid = 0;
    std::string codec;
    std::vector<std::uint8_t> codec_private;
    std::vector<std::uint8_t> header;  ///< header removal bytes put back in front of every frame
    bool zlib_frames = false;
    std::uint64_t frames = 0;
    std::uint64_t bytes = 0;
    Digest data;                       ///< every frame, each preceded by its size
    Digest side;                       ///< block additions and discard padding, in block order
    std::unique_ptr<AudioFrames> audio; ///< what the frames of a codec chisel recompresses decode to
    bool decodes = true;               ///< every one of them did
    std::unique_ptr<KeptFrames> kept;  ///< of an AAC track
    Digest timing;                     ///< when every block plays, its flags, frame count, duration and references
    std::uint32_t rate = 0;            ///< of a FLAC track
    std::int64_t first_time = 0;       ///< of its first block, in nanoseconds
    std::vector<std::int32_t> late;    ///< for every frame, microseconds from when the samples before it end
    std::vector<std::uint32_t> lengths;  ///< of every frame, in samples
    double slack = 0;                  ///< microseconds its timestamps can be off
};

/**
 * @brief Where the file's own index says an element is: a SeekHead entry or a cue.
 */
struct IndexEntry {
    std::uint64_t position = 0;          ///< relative to the segment data
    std::uint32_t id = 0;                ///< what has to be there
    std::optional<std::uint64_t> block;  ///< for a cue, its block relative to the cluster data
    std::uint64_t track = 0;             ///< for a cue, the track it's for
};

struct Tracks {
    std::map<std::uint64_t, Track> by_number;
    std::vector<IndexEntry> index;
    std::int64_t cluster_time = 0;  ///< timestamp of the cluster being read
    std::uint64_t scale = kUsualScale;
    std::string error;
    KeptFolder* folder = nullptr;
};

bool parse_track_entry(const std::uint8_t* p, const std::size_t len, Tracks& tracks) {
    std::uint64_t number = 0;
    Track track;
    bool private_zlib = false;
    int encodings = 0;
    bool ok = for_children(p, len, [&](const std::uint32_t id, const std::uint8_t* d, const std::size_t n) {
        if (id == kTrackNumber) number = unsigned_value(d, n);
        else if (id == kTrackUid) track.uid = unsigned_value(d, n);
        else if (id == kCodecId) track.codec.assign(reinterpret_cast<const char*>(d), strnlen(reinterpret_cast<const char*>(d), n));
        else if (id == kCodecPrivate) track.codec_private.assign(d, d + n);
        else if (id == kContentEncodings) {
            return for_children(d, n, [&](const std::uint32_t eid, const std::uint8_t* e, const std::size_t en) {
                if (eid != kContentEncoding) return true;
                ++encodings;
                std::uint64_t scope = 1, type = 0, algo = 0;
                std::vector<std::uint8_t> settings;
                bool compressed = false, encrypted = false;
                const bool parsed = for_children(e, en, [&](const std::uint32_t cid, const std::uint8_t* c, const std::size_t cn) {
                    if (cid == kEncodingScope) scope = unsigned_value(c, cn);
                    else if (cid == kEncodingType) type = unsigned_value(c, cn);
                    else if (cid == kEncryption) encrypted = true;
                    else if (cid == kCompression) {
                        compressed = true;
                        return for_children(c, cn, [&](const std::uint32_t aid, const std::uint8_t* a, const std::size_t an) {
                            if (aid == kCompAlgo) algo = unsigned_value(a, an);
                            else if (aid == kCompSettings) settings.assign(a, a + an);
                            return true;
                        });
                    }
                    return true;
                });
                if (!parsed || encrypted || type != 0 || !compressed) {
                    tracks.error = "encrypted or unknown track encoding";
                    return false;
                }
                if (algo == 3) {
                    if (scope & 1) track.header = settings;
                } else if (algo == 0) {
                    track.zlib_frames = (scope & 1) != 0;
                    private_zlib = (scope & 2) != 0;
                } else {
                    tracks.error = "bzlib or lzo compressed track";
                    return false;
                }
                return true;
            });
        }
        return true;
    });
    if (!ok) {
        if (tracks.error.empty()) tracks.error = "unreadable track entry";
        return false;
    }
    if (encodings > 1) {
        tracks.error = "cascaded track encodings";
        return false;
    }
    if (private_zlib && !track.codec_private.empty()) {
        auto plain = inflate_all(track.codec_private.data(), track.codec_private.size());
        if (!plain) {
            tracks.error = "undecodable codec private data";
            return false;
        }
        track.codec_private = std::move(*plain);
    }
    if (number == 0) {
        tracks.error = "track without a number";
        return false;
    }
    track.audio = AudioFrames::for_track(track.codec, track.codec_private);
    if (const auto& info = track.codec_private; track.codec == "A_FLAC" && info.size() >= 42) {
        track.rate = static_cast<std::uint32_t>(info[18]) << 12 | static_cast<std::uint32_t>(info[19]) << 4 | info[20] >> 4;
    }
    if (track.codec == "A_AAC") {
        if (const auto rate = aac_rate_index(track.codec_private)) {
            track.kept = std::make_unique<KeptFrames>();
            track.kept->path = tracks.folder->next_file();
            track.kept->out.open(track.kept->path, std::ios::binary | std::ios::trunc);
            track.kept->rate_index = *rate;
        }
    }
    tracks.by_number[number] = std::move(track);
    return true;
}

// whether the blocks of a FLAC track are as long as its STREAMINFO says, all but the last
bool within_declared(const Track& t) {
    const auto declared = [&](const std::size_t at) { return static_cast<std::uint32_t>(t.codec_private[at] << 8 | t.codec_private[at + 1]); };
    const std::uint32_t least = declared(8), most = declared(10);
    return !t.lengths.empty() && t.lengths.back() <= most &&
           std::all_of(t.lengths.begin(), t.lengths.end() - 1, [&](const std::uint32_t n) { return n >= least && n <= most; });
}

/**
 * @brief Adds the frames of a Block or SimpleBlock to their track's digest, and what it says of when they play.
 */
bool add_block(const std::uint8_t* p, const std::size_t len, Tracks& tracks, std::uint64_t& number, const std::uint32_t kind) {
    BlockView block;
    if (!split_block(p, len, block)) return false;
    number = block.track;
    auto it = tracks.by_number.find(number);
    if (it == tracks.by_number.end()) {
        tracks.error = "block of undeclared track " + std::to_string(number);
        return false;
    }
    Track& track = it->second;
    track.timing.add_number(static_cast<std::uint64_t>(tracks.cluster_time + block.timestamp));
    track.timing.add_number(kind << 8 | (block.flags & ~0x06u));
    track.timing.add_number(block.frames.size());
    if (track.rate != 0 && track.audio) {
        const auto tick = static_cast<std::int64_t>(tracks.scale);
        const std::int64_t time = (tracks.cluster_time + block.timestamp) * tick;
        if (track.frames == 0) track.first_time = time;
        const double due = static_cast<double>(track.audio->stream().samples) * 1e9 / track.rate;
        const double late = (static_cast<double>(time - track.first_time) - due) / 1000;
        track.late.insert(track.late.end(), block.frames.size(), static_cast<std::int32_t>(std::clamp(late, -2e9, 2e9)));
        // the writer of a frame of another length rounds once more than the source's
        track.slack = std::max(3.0 * static_cast<double>(tick) / 1000, 2000.0);
    }

    for (const auto& [frame, size] : block.frames) {
        std::vector<std::uint8_t> plain;
        if (track.zlib_frames) {
            auto inflated = inflate_all(frame, size);
            if (!inflated) {
                tracks.error = "undecodable zlib frame in track " + std::to_string(number);
                return false;
            }
            plain = std::move(*inflated);
        }
        const std::uint8_t* data = track.zlib_frames ? plain.data() : frame;
        const std::size_t data_size = track.zlib_frames ? plain.size() : size;
        track.data.add_number(track.header.size() + data_size);
        track.data.add(track.header.data(), track.header.size());
        track.data.add(data, data_size);
        if (track.audio && track.decodes) {
            std::vector<std::uint8_t> whole;
            if (!track.header.empty()) {
                whole = track.header;
                whole.insert(whole.end(), data, data + data_size);
            }
            const std::size_t whole_size = track.header.size() + data_size;
            const std::uint64_t before = track.audio->stream().samples;
            track.decodes = track.audio->decode(whole.empty() ? data : whole.data(), whole_size) == whole_size;
            if (track.rate != 0) track.lengths.push_back(static_cast<std::uint32_t>(track.audio->stream().samples - before));
        }
        if (track.kept) {
            for (const auto& [part, n] : {std::pair{std::as_const(track.header).data(), track.header.size()}, std::pair{data, data_size}}) {
                track.kept->out.write(reinterpret_cast<const char*>(part), static_cast<std::streamsize>(n));
            }
            track.kept->sizes.push_back(static_cast<std::uint32_t>(track.header.size() + data_size));
        }
        track.bytes += track.header.size() + data_size;
        ++track.frames;
    }
    return true;
}

bool add_cluster_child(const std::uint32_t id, const std::uint8_t* d, const std::size_t n, Tracks& tracks) {
    std::uint64_t number = 0;
    if (id == kTimestamp) {
        tracks.cluster_time = static_cast<std::int64_t>(unsigned_value(d, n));
        return true;
    }
    if (id == kSimpleBlock) return add_block(d, n, tracks, number, id);
    if (id == kEncryptedBlock) {
        tracks.error = "encrypted block";
        return false;
    }
    if (id != kBlockGroup) return true;

    // what a player needs besides the frames: additions (alpha, hdr metadata) and discard padding
    const std::uint8_t* block = nullptr;
    std::size_t block_size = 0;
    Digest side;
    Digest timing;
    const bool parsed = for_children(d, n, [&](const std::uint32_t gid, const std::uint8_t* g, const std::size_t gn) {
        if (gid == kBlock) {
            if (block != nullptr) return false;
            block = g;
            block_size = gn;
        } else if (gid == kDiscardPadding) {
            side.add_number(gid);
            side.add_number(static_cast<std::uint64_t>(signed_value(g, gn)));
        } else if (gid == kBlockDuration) {
            timing.add_number(gid);
            timing.add_number(unsigned_value(g, gn));
        } else if (gid == kReferenceBlock) {
            timing.add_number(gid);
            timing.add_number(static_cast<std::uint64_t>(signed_value(g, gn)));
        } else if (gid == kBlockAdditions) {
            return for_children(g, gn, [&](const std::uint32_t mid, const std::uint8_t* m, const std::size_t mn) {
                if (mid != kBlockMore) return true;
                std::uint64_t add_id = 1;
                const std::uint8_t* extra = nullptr;
                std::size_t extra_size = 0;
                const bool more = for_children(m, mn, [&](const std::uint32_t aid, const std::uint8_t* a, const std::size_t an) {
                    if (aid == kBlockAddId) add_id = unsigned_value(a, an);
                    else if (aid == kBlockAdditional) extra = a, extra_size = an;
                    return true;
                });
                side.add_number(add_id);
                side.add_number(extra_size);
                if (extra != nullptr) side.add(extra, extra_size);
                return more;
            });
        }
        return true;
    });
    if (!parsed || block == nullptr || !add_block(block, block_size, tracks, number, id)) return false;
    tracks.by_number[number].timing.add_number(static_cast<std::uint64_t>(timing.crc) << 32 | timing.adler);
    if (side.bytes != 0) {
        Digest& to = tracks.by_number[number].side;
        to.add_number(tracks.by_number[number].frames);
        to.add_number(side.crc);
        to.add_number(side.adler);
        to.add_number(side.bytes);
    }
    return true;
}

bool parse_seek_head(const std::uint8_t* p, const std::size_t len, Tracks& tracks) {
    return for_children(p, len, [&](const std::uint32_t id, const std::uint8_t* d, const std::size_t n) {
        if (id != kSeek) return true;
        IndexEntry entry;
        bool have_position = false;
        const bool parsed = for_children(d, n, [&](const std::uint32_t sid, const std::uint8_t* v, const std::size_t vn) {
            if (sid == kSeekId) entry.id = static_cast<std::uint32_t>(unsigned_value(v, std::min<std::size_t>(vn, 4)));
            else if (sid == kSeekPosition) entry.position = unsigned_value(v, vn), have_position = true;
            return true;
        });
        if (!parsed || entry.id == 0 || !have_position) return false;
        tracks.index.push_back(entry);
        return true;
    });
}

bool parse_cues(const std::uint8_t* p, const std::size_t len, Tracks& tracks) {
    return for_children(p, len, [&](const std::uint32_t id, const std::uint8_t* d, const std::size_t n) {
        if (id != kCuePoint) return true;
        return for_children(d, n, [&](const std::uint32_t pid, const std::uint8_t* q, const std::size_t qn) {
            if (pid != kCueTrackPositions) return true;
            IndexEntry entry{.id = kCluster};
            bool have_cluster = false;
            const bool parsed = for_children(q, qn, [&](const std::uint32_t cid, const std::uint8_t* v, const std::size_t vn) {
                if (cid == kCueTrack) entry.track = unsigned_value(v, vn);
                else if (cid == kCueClusterPosition) entry.position = unsigned_value(v, vn), have_cluster = true;
                else if (cid == kCueRelativePosition) entry.block = unsigned_value(v, vn);
                return true;
            });
            if (!parsed || !have_cluster || entry.track == 0) return false;
            tracks.index.push_back(entry);
            return true;
        });
    });
}

std::string check_index(FileReader& file, const Tracks& tracks, const std::uint64_t segment_data, const std::uint64_t segment_end) {
    for (const IndexEntry& entry : tracks.index) {
        const char* what = entry.track != 0 ? "a cue" : "a SeekHead entry";
        if (entry.track != 0 && !tracks.by_number.contains(entry.track)) return std::string(what) + " names an undeclared track";
        std::uint32_t id = 0;
        std::uint64_t size = 0, head = 0;
        const std::uint64_t at = segment_data + entry.position;
        if (entry.position >= segment_end - segment_data || !file.header(at, id, size, head) || id != entry.id) {
            return std::string(what) + " points at the wrong place";
        }
        if (entry.block) {
            const std::uint64_t cluster_data = at + head;
            if (cluster_data >= segment_end || *entry.block >= segment_end - cluster_data ||
                !file.header(cluster_data + *entry.block, id, size, head) || (id != kSimpleBlock && id != kBlockGroup)) {
                return std::string(what) + " points at the wrong block";
            }
        }
    }
    return {};
}

/**
 * @brief Reads every track of a Matroska file; with verify_index, also requires the SeekHead and the cues
 * to point at what they claim and the segment to end within the file.
 */
Tracks read_tracks(const fs::path& path, const bool verify_index, KeptFolder& folder) {
    Tracks tracks;
    tracks.folder = &folder;
    FileReader file(path);
    std::uint32_t id = 0;
    std::uint64_t size = 0, head = 0;
    if (!file.ok() || !file.header(0, id, size, head) || id != kEbmlHeader || size == kUnknownSize) {
        tracks.error = "not a Matroska file";
        return tracks;
    }
    std::uint64_t at = head + size;
    if (!file.header(at, id, size, head) || id != kSegment) {
        tracks.error = "no segment";
        return tracks;
    }
    at += head;
    const std::uint64_t segment_data = at;
    if (verify_index && size != kUnknownSize && size > file.size() - std::min(file.size(), at)) {
        tracks.error = "the segment runs past the end of the file";
        return tracks;
    }
    const std::uint64_t segment_end = size == kUnknownSize ? file.size() : std::min(file.size(), at + size);
    // a rewrite keeps one segment: anything after it would be lost
    if (segment_end < file.size()) {
        tracks.error = "data after the segment";
        return tracks;
    }
    bool have_tracks = false;
    std::vector<std::uint8_t> buffer;

    while (at < segment_end) {
        // what can't be read can't be compared either, and a rewrite would drop it
        if (!file.header(at, id, size, head)) {
            tracks.error = "unreadable data at offset " + std::to_string(at);
            return tracks;
        }
        const std::uint64_t data = at + head;
        if (id == kCluster && size == kUnknownSize) {
            // children up to the next top level element
            std::uint64_t child = data;
            while (child < segment_end) {
                std::uint32_t cid = 0;
                std::uint64_t csize = 0, chead = 0;
                if (!file.header(child, cid, csize, chead)) {
                    tracks.error = "unreadable data at offset " + std::to_string(child);
                    return tracks;
                }
                if (is_level1(cid)) break;
                if (chead > segment_end - child || csize == kUnknownSize || csize > segment_end - child - chead || csize > kMaxElement) {
                    tracks.error = "unreadable cluster";
                    return tracks;
                }
                buffer.resize(static_cast<std::size_t>(csize));
                if (!file.read(child + chead, buffer.data(), buffer.size()) ||
                    !add_cluster_child(cid, buffer.data(), buffer.size(), tracks)) {
                    if (tracks.error.empty()) tracks.error = "unreadable block";
                    return tracks;
                }
                child += chead + csize;
            }
            at = child;
            continue;
        }
        if (head > segment_end - at || size == kUnknownSize || size > segment_end - data) {
            tracks.error = "element running past the segment";
            return tracks;
        }
        if (id == kInfo || id == kTracks || id == kCluster || (verify_index && (id == kSeekHead || id == kCues))) {
            if (size > kMaxElement) {
                tracks.error = "element too large to verify";
                return tracks;
            }
            buffer.resize(static_cast<std::size_t>(size));
            if (!file.read(data, buffer.data(), buffer.size())) {
                tracks.error = "truncated file";
                return tracks;
            }
            bool parsed = false;
            if (id == kTracks) {
                parsed = for_children(buffer.data(), buffer.size(), [&](const std::uint32_t tid, const std::uint8_t* t, const std::size_t tn) {
                    return tid != kTrackEntry || parse_track_entry(t, tn, tracks);
                });
            } else if (id == kInfo) {
                parsed = for_children(buffer.data(), buffer.size(), [&](const std::uint32_t iid, const std::uint8_t* v, const std::size_t vn) {
                    if (iid == kTimestampScale) tracks.scale = unsigned_value(v, vn);
                    return true;
                });
            } else if (id == kCluster) {
                parsed = for_children(buffer.data(), buffer.size(), [&](const std::uint32_t cid, const std::uint8_t* c, const std::size_t cn) {
                    return add_cluster_child(cid, c, cn, tracks);
                });
            } else {
                parsed = id == kSeekHead ? parse_seek_head(buffer.data(), buffer.size(), tracks) : parse_cues(buffer.data(), buffer.size(), tracks);
            }
            if (!parsed) {
                if (tracks.error.empty()) {
                    tracks.error = id == kInfo ? "unreadable segment information" : id == kTracks ? "unreadable tracks" : id == kCluster ? "unreadable cluster" : id == kSeekHead ? "unreadable SeekHead" : "unreadable cues";
                }
                return tracks;
            }
            have_tracks = have_tracks || id == kTracks;
        }
        at = data + size;
    }
    if (!have_tracks) tracks.error = "no tracks";
    else if (verify_index) tracks.error = check_index(file, tracks, segment_data, segment_end);
    return tracks;
}

std::string name_of(const std::uint64_t number, const Track& t) {
    return "track " + std::to_string(number) + " (" + t.codec + ")";
}

/// @brief Whether every frame of an AAC track holds what the same one of the other does.
bool same_kept_frames(KeptFrames& a, KeptFrames& b) {
    a.out.close();
    b.out.close();
    if (!a.out || !b.out || a.rate_index != b.rate_index || a.sizes.size() != b.sizes.size()) return false;
    struct Batch {
        std::ifstream in;
        std::vector<std::uint8_t> data;
        std::vector<std::size_t> starts;

        bool read(const std::vector<std::uint32_t>& sizes, const std::size_t first, const std::size_t last) {
            starts.assign(1, 0);
            for (std::size_t i = first; i < last; ++i) starts.push_back(starts.back() + sizes[i]);
            data.resize(starts.back());
            in.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()));
            return static_cast<bool>(in);
        }
    };
    Batch x{.in = std::ifstream(a.path, std::ios::binary), .data = {}, .starts = {}};
    Batch y{.in = std::ifstream(b.path, std::ios::binary), .data = {}, .starts = {}};
    constexpr std::size_t kFrames = 4096;
    for (std::size_t first = 0; first < a.sizes.size(); first += kFrames) {
        const std::size_t last = std::min(first + kFrames, a.sizes.size());
        if (!x.read(a.sizes, first, last) || !y.read(b.sizes, first, last)) return false;
        std::atomic<bool> same = true;
        run_parallel(last - first, [&](const std::size_t i) {
            if (same && !aacpacker::verify_frame_equal(x.data.data() + x.starts[i], x.starts[i + 1] - x.starts[i],
                                                       y.data.data() + y.starts[i], y.starts[i + 1] - y.starts[i], a.rate_index)) {
                same = false;
            }
        });
        if (!same) return false;
    }
    return true;
}

/// @brief Whether two tracks chisel recompresses declare the same stream, up to the size of its frames.
bool same_stream(const Track& t, const Track& u, const bool redivided = false) {
    std::vector<std::uint8_t> a = t.codec_private;
    std::vector<std::uint8_t> b = u.codec_private;
    if (t.codec == "A_FLAC" && a.size() >= 18 && b.size() >= 18) {
        // STREAMINFO's smallest and largest frame, and block when those change too
        std::fill(a.begin() + (redivided ? 8 : 12), a.begin() + 18, std::uint8_t{0});
        std::fill(b.begin() + (redivided ? 8 : 12), b.begin() + 18, std::uint8_t{0});
    }
    if (t.codec == "A_VORBIS") {
        // the setup header has the codebooks, and the frames were decoded with it
        const auto x = vorbis::split_headers(a), y = vorbis::split_headers(b);
        return x && y && x->identification == y->identification && x->comment == y->comment;
    }
    return a == b;
}

/// @brief Whether u is t with its FLAC audio divided into other frames: the same samples at the same times.
bool same_redivided(const Track& t, const Track& u) {
    if (t.rate == 0 || !t.audio || !u.audio || !t.decodes || !u.decodes || t.side.bytes != 0 || u.side.bytes != 0) return false;
    if (!same_stream(t, u, true) || t.audio->stream() != u.audio->stream() || t.first_time != u.first_time) return false;
    if (!within_declared(t) || !within_declared(u) || t.late.size() != t.lengths.size() || u.late.size() != u.lengths.size()) return false;
    const double slack = std::max(t.slack, u.slack);
    // the frame of t a frame of u starts in says when it plays, and the ones that start inside it have to agree
    std::size_t i = 0;
    std::uint64_t end = t.lengths.front();
    std::uint64_t from = 0;
    for (std::size_t k = 0; k < u.lengths.size(); ++k) {
        const std::uint64_t to = from + u.lengths[k];
        while (end <= from) end += t.lengths.at(++i);
        const double late = t.late[i];
        if (std::abs(u.late[k] - late) > slack) return false;
        while (end < to) {
            end += t.lengths.at(++i);
            if (std::abs(t.late[i] - late) > slack) return false;
        }
        from = to;
    }
    return true;
}

std::string compare(const Tracks& ta, const Tracks& tb) {
    if (!tb.error.empty()) return "the result can't be read: " + tb.error;

    // tracks are matched by uid, then by number; a track without frames may be dropped
    std::map<std::uint64_t, std::uint64_t> number_of_uid;
    for (const auto& [number, u] : tb.by_number) {
        if (u.uid != 0) number_of_uid[u.uid] = number;
    }
    std::map<std::uint64_t, bool> matched;
    for (const auto& [number, t] : ta.by_number) {
        const auto by_uid = t.uid != 0 ? number_of_uid.find(t.uid) : number_of_uid.end();
        const std::uint64_t other = by_uid != number_of_uid.end() ? by_uid->second : number;
        const auto it = tb.by_number.find(other);
        if (it == tb.by_number.end() || matched[other]) {
            if (t.frames == 0) continue;
            return name_of(number, t) + " is missing";
        }
        matched[other] = true;
        const Track& u = it->second;
        if (t.uid != 0 && t.uid != u.uid) return name_of(number, t) + ": different track uid";
        if (t.codec != u.codec) return name_of(number, t) + " became " + u.codec;
        // new frames for the same audio
        if (t.audio && (t.data != u.data || t.codec_private != u.codec_private) && t.decodes && u.decodes && t.frames == u.frames && t.audio->audio() == u.audio->audio() &&
            same_stream(t, u) && t.timing == u.timing && t.side == u.side) {
            continue;
        }
        // other FLAC frames for the same samples, at the same times
        if (same_redivided(t, u)) continue;
        if (t.kept && u.kept && t.data != u.data && same_stream(t, u) && t.timing == u.timing && t.side == u.side && same_kept_frames(*t.kept, *u.kept)) {
            continue;
        }
        if (t.codec_private != u.codec_private) return name_of(number, t) + ": different codec private data";
        if (t.frames != u.frames || t.bytes != u.bytes) {
            return name_of(number, t) + ": " + std::to_string(t.frames) + " frames, " + std::to_string(t.bytes) +
                   " bytes, read back as " + std::to_string(u.frames) + " frames, " + std::to_string(u.bytes) + " bytes";
        }
        if (t.data != u.data) return name_of(number, t) + ": different frames";
        if (t.timing != u.timing) return name_of(number, t) + ": different timestamps";
        if (t.side != u.side) return name_of(number, t) + ": different block additions or discard padding";
    }
    for (const auto& [number, u] : tb.by_number) {
        if (!matched[number] && u.frames != 0) return name_of(number, u) + " appeared";
    }
    return {};
}

} // namespace

MkvTrackComparison compare_mkv_tracks(const fs::path& source, const fs::path& result) {
    KeptFolder folder(source);
    const Tracks ta = read_tracks(source, false, folder);
    if (!ta.error.empty()) return {.source_read = false, .difference = ta.error};
    return {.source_read = true, .difference = compare(ta, read_tracks(result, true, folder))};
}

} // namespace chisel
