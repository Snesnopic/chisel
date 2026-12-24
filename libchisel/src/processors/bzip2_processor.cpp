//
// Created by Giuseppe Francione on 25/03/26.
//

#include "../../include/bzip2_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/random_utils.hpp"
#include "../../include/file_utils.hpp"
#include "../../include/thread_pool.hpp"
#include <bzlib.h>
#include <algorithm>
#include <array>
#include <bit>
#include <fstream>
#include <limits>
#include <span>
#include <vector>
#include <stdexcept>


namespace chisel {

// payload of all concatenated streams; nullopt, with the reason in why, when the input doesn't decode to its end
// (bzlib has no concatenation flag: BZ2_bzDecompress only ever handles one stream,
// so the caller must re-init after BZ_STREAM_END while input remains, same as bzip2/bunzip2 itself)
static std::optional<std::vector<uint8_t>> decode_streams(const std::span<const uint8_t> compressed, std::string& why) {
    std::vector<uint8_t> decompressed;
    constexpr std::size_t chunk_size = 65536;
    std::vector<uint8_t> out_buf(chunk_size);

    std::size_t pos = 0;
    while (pos < compressed.size()) {
        bz_stream strm{};
        int ret = BZ2_bzDecompressInit(&strm, 0, 0);
        if (ret != BZ_OK) throw std::runtime_error("FAILED TO INIT BZIP2 DECODER");
        const bool first_stream = pos == 0;

        do {
            if (stop_requested()) {
                BZ2_bzDecompressEnd(&strm);
                throw Interrupted{};
            }
            // bzlib takes at most UINT_MAX bytes a call, as char* instead of uint8_t*
            const auto given = static_cast<unsigned int>(
                std::min<std::size_t>(compressed.size() - pos, std::numeric_limits<unsigned int>::max()));
            strm.next_in = reinterpret_cast<char*>(const_cast<uint8_t*>(compressed.data() + pos));
            strm.avail_in = given;
            strm.next_out = reinterpret_cast<char*>(out_buf.data());
            strm.avail_out = static_cast<unsigned int>(out_buf.size());

            ret = BZ2_bzDecompress(&strm);
            pos += given - strm.avail_in;
            if (ret == BZ_DATA_ERROR || ret == BZ_DATA_ERROR_MAGIC) {
                BZ2_bzDecompressEnd(&strm);
                why = ret == BZ_DATA_ERROR ? "corrupt data" : first_stream ? "not a bzip2 stream" : "data after the last stream";
                return std::nullopt;
            }
            if (ret != BZ_OK && ret != BZ_STREAM_END) {
                BZ2_bzDecompressEnd(&strm);
                throw std::runtime_error("BZIP2 DECOMPRESSION FAILED: " + std::to_string(ret));
            }

            const std::size_t written = out_buf.size() - strm.avail_out;
            if (written > 0) {
                decompressed.insert(decompressed.end(), out_buf.data(), out_buf.data() + written);
            }

            // waiting for input with room left for output, as bzip2 itself tells an unexpected end of file
            if (ret == BZ_OK && pos == compressed.size() && strm.avail_out > 0) {
                BZ2_bzDecompressEnd(&strm);
                why = "stream ends early";
                return std::nullopt;
            }
        } while (ret != BZ_STREAM_END);

        BZ2_bzDecompressEnd(&strm);
    }

    return decompressed;
}

// a stream is a 32-bit header, its blocks and an end mark, each at any bit: blocks don't depend on one another
constexpr uint64_t kBlockMark = 0x314159265359;
constexpr uint64_t kEndMark = 0x177245385090;
constexpr std::size_t kHeaderBits = 32;
constexpr std::size_t kMarkBits = 48;
constexpr std::size_t kCrcBits = 32;
constexpr int kLevel = 9;

// up to 57 bits from any position
static uint64_t bits_at(const std::span<const uint8_t> data, const std::size_t bit, const unsigned count) {
    uint64_t v = 0;
    const std::size_t first = bit / 8;
    if (first + 8 <= data.size()) {
        v = read_be64(data.data() + first);
    } else {
        for (std::size_t i = 0; i < 8; ++i) v = v << 8 | (first + i < data.size() ? data[first + i] : 0);
    }
    return v << (bit % 8) >> (64 - count);
}

class BitWriter {
public:
    void put(const uint64_t value, const unsigned count) {
        for (unsigned left = count; left > 0;) {
            const unsigned take = std::min(left, 32U);
            left -= take;
            pending_ = pending_ << take | (value >> left & ((uint64_t{1} << take) - 1));
            held_ += take;
            while (held_ >= 8) {
                held_ -= 8;
                out_.push_back(static_cast<uint8_t>(pending_ >> held_));
            }
        }
    }

    void copy(const std::span<const uint8_t> data, std::size_t begin, const std::size_t end) {
        for (; begin + 32 <= end; begin += 32) put(bits_at(data, begin, 32), 32);
        if (begin < end) put(bits_at(data, begin, static_cast<unsigned>(end - begin)), static_cast<unsigned>(end - begin));
    }

    std::vector<uint8_t> finish() {
        if (held_ > 0) put(0, 8 - held_);
        return std::move(out_);
    }

private:
    std::vector<uint8_t> out_;
    uint64_t pending_ = 0;
    unsigned held_ = 0;
};

struct Mark {
    std::size_t bit;
    bool end;
};

static std::vector<Mark> find_marks(const std::span<const uint8_t> data) {
    // at any of the 8 shifts, the last but one of the 7 bytes a mark touches is whole
    std::array<bool, 256> candidate{};
    for (unsigned shift = 0; shift < 8; ++shift) {
        for (const uint64_t mark : {kBlockMark, kEndMark}) candidate[mark >> (8 - shift) & 0xFF] = true;
    }
    std::vector<Mark> marks;
    uint64_t window = 0;
    for (std::size_t i = 0; i < data.size(); ++i) {
        window = window << 8 | data[i];
        if (!candidate[window >> 8 & 0xFF] || i < 5) continue;
        for (unsigned shift = 8; shift-- > 0;) {
            const uint64_t v = window >> shift & ((uint64_t{1} << kMarkBits) - 1);
            if (v == kBlockMark || v == kEndMark) marks.push_back({(i + 1) * 8 - shift - kMarkBits, v == kEndMark});
        }
    }
    return marks;
}

// decode_streams() with the blocks shared among the workers; nullopt when anything at all is out of place
static std::optional<std::vector<uint8_t>> decode_blocks(const std::span<const uint8_t> data) {
    struct Block {
        std::size_t begin;
        std::size_t end;
        uint8_t level;
    };
    const std::vector<Mark> marks = find_marks(data);
    std::vector<Block> blocks;
    std::size_t next = 0;
    for (std::size_t at = 0; at < data.size();) {
        if (data.size() - at < 14 || bits_at(data, at * 8, 24) != 0x425A68) return std::nullopt;
        const uint8_t level = data[at + 3];
        if (level < '1' || level > '9') return std::nullopt;
        uint32_t crc = 0;
        if (next == marks.size() || marks[next].bit != at * 8 + kHeaderBits) return std::nullopt;
        for (; !marks[next].end; ++next) {
            if (next + 1 == marks.size()) return std::nullopt;
            blocks.push_back({marks[next].bit, marks[next + 1].bit, level});
            crc = std::rotl(crc, 1) ^ static_cast<uint32_t>(bits_at(data, marks[next].bit + kMarkBits, kCrcBits));
        }
        const std::size_t end = marks[next++].bit + kMarkBits + kCrcBits;
        if (end > data.size() * 8 || bits_at(data, end - kCrcBits, kCrcBits) != crc) return std::nullopt;
        at = (end + 7) / 8;
    }

    std::vector<uint8_t> all;
    constexpr std::size_t batch = 128;
    for (std::size_t first = 0; first < blocks.size(); first += batch) {
        std::vector<std::optional<std::vector<uint8_t>>> parts(std::min(batch, blocks.size() - first));
        run_parallel(parts.size(), [&](const std::size_t i) {
            const Block& block = blocks[first + i];
            BitWriter stream;
            stream.put(0x425A6800U | block.level, kHeaderBits);
            stream.copy(data, block.begin, block.end);
            stream.put(kEndMark, kMarkBits);
            stream.put(bits_at(data, block.begin + kMarkBits, kCrcBits), kCrcBits);
            std::string why;
            parts[i] = decode_streams(stream.finish(), why);
        });
        for (auto& part : parts) {
            if (!part) return std::nullopt;
            all.insert(all.end(), part->begin(), part->end());
            part.reset();
        }
    }
    return all;
}

static std::optional<std::vector<uint8_t>> decode_bzip2(const std::vector<uint8_t>& compressed, std::string& why) {
    const ThreadPool* pool = ThreadPool::current();
    if (pool && pool->size() > 1) {
        if (auto decoded = decode_blocks(compressed)) return decoded;
    }
    return decode_streams(compressed, why);
}

// where bzlib would begin each block, from what its run-length pass writes: 4 bytes and a count for a run of 4 to 255
static std::vector<std::size_t> block_starts(const std::span<const uint8_t> raw) {
    constexpr std::size_t block_size = kLevel * 100000 - 19;
    std::vector<std::size_t> starts{0};
    std::size_t filled = 0;
    for (std::size_t at = 0; at < raw.size();) {
        std::size_t run = 1;
        while (run < 255 && at + run < raw.size() && raw[at + run] == raw[at]) ++run;
        filled += run < 4 ? run : 5;
        at += run;
        // a run is written once the byte after it is read; if that's the last byte, it still goes in
        if (filled >= block_size && at + 1 < raw.size()) {
            starts.push_back(at);
            filled = 0;
        }
    }
    return starts;
}

// a whole stream of one block
static std::vector<uint8_t> encode_block(const std::span<const uint8_t> raw) {
    std::vector<uint8_t> out(kLevel * 110000);
    auto size = static_cast<unsigned int>(out.size());
    char empty = 0;
    char* in = raw.empty() ? &empty : reinterpret_cast<char*>(const_cast<uint8_t*>(raw.data()));
    const int ret = BZ2_bzBuffToBuffCompress(reinterpret_cast<char*>(out.data()), &size, in,
                                             static_cast<unsigned int>(raw.size()), kLevel, 0, 0);
    if (ret != BZ_OK) throw std::runtime_error("BZIP2 COMPRESSION FAILED: " + std::to_string(ret));
    out.resize(size);
    out.shrink_to_fit();
    return out;
}

// the bytes bzlib writes at level 9, with the blocks shared among the workers
static std::vector<uint8_t> encode_bzip2(const std::span<const uint8_t> raw) {
    const std::vector<std::size_t> starts = block_starts(raw);
    std::vector<std::vector<uint8_t>> streams(starts.size());
    run_parallel(starts.size(), [&](const std::size_t i) {
        const std::size_t end = i + 1 < starts.size() ? starts[i + 1] : raw.size();
        streams[i] = encode_block(raw.subspan(starts[i], end - starts[i]));
    });
    if (streams.size() == 1) return std::move(streams.front());

    BitWriter out;
    out.copy(streams.front(), 0, kHeaderBits);
    uint32_t crc = 0;
    for (const auto& stream : streams) {
        // the CRC of the stream is that of its only block
        const uint64_t block_crc = bits_at(stream, kHeaderBits + kMarkBits, kCrcBits);
        std::size_t end = stream.size() * 8 - kMarkBits - kCrcBits;
        unsigned padding = 0;
        while (bits_at(stream, end, kMarkBits) != kEndMark || bits_at(stream, end + kMarkBits, kCrcBits) != block_crc) {
            if (++padding == 8) throw std::runtime_error("BZIP2 STREAM WITHOUT ITS END MARK");
            --end;
        }
        out.copy(stream, kHeaderBits, end);
        crc = std::rotl(crc, 1) ^ static_cast<uint32_t>(block_crc);
    }
    out.put(kEndMark, kMarkBits);
    out.put(crc, kCrcBits);
    return out.finish();
}

std::optional<ExtractedContent> Bzip2Processor::prepare_extraction(const std::filesystem::path& input_path) {
    Logger::log(LogLevel::Debug, "STARTING BZIP2 EXTRACTION FOR " + input_path.string(), get_name());

    const auto input_data = read_file(input_path);
    std::string why;
    const auto raw_data = decode_bzip2(input_data, why);
    if (!raw_data) {
        Logger::log(LogLevel::Warning, "Damaged bzip2 stream (" + why + "), left as is: " + input_path.string(), get_name());
        return std::nullopt;
    }

    // the temp dir only once there's something to put in it
    ExtractedContent content;
    content.original_path = input_path;
    content.temp_dir = make_temp_dir_for(input_path, "bzip2");

    // strip extension to expose inner format
    std::filesystem::path inner_name = input_path.filename();
    if (inner_name.extension() == ".bz2") {
        inner_name.replace_extension();
    } else {
        inner_name = short_name(input_path) += ".dec";
    }

    std::filesystem::path inner_path = content.temp_dir / inner_name;

    if (!write_file(inner_path, *raw_data)) {
        cleanup_temp_dir(content.temp_dir, get_name());
        throw std::runtime_error("CANNOT CREATE INNER FILE FOR BZIP2");
    }

    content.extracted_files.push_back(inner_path);
    content.format = ContainerFormat::Unknown;

    return content;
}

std::filesystem::path Bzip2Processor::finalize_extraction(const ExtractedContent& content, const ProcessingOptions&) {
    Logger::log(LogLevel::Debug, "STARTING BZIP2 FINALIZATION FOR " + content.original_path.string(), get_name());

    if (content.extracted_files.empty()) {
        throw std::runtime_error("NO FILES TO COMPRESS FOR BZIP2");
    }

    const auto& inner_path = content.extracted_files.front();
    const auto raw_data = read_file(inner_path);

    const auto compressed = encode_bzip2(raw_data);

    std::filesystem::path output_path = std::filesystem::temp_directory_path() /
        temp_name(content.original_path, "_final", ".bz2");

    std::ofstream out_file(output_path, std::ios::binary);
    if (!out_file) throw std::runtime_error("CANNOT OPEN OUTPUT FILE: " + output_path.string());

    out_file.write(reinterpret_cast<const char*>(compressed.data()), static_cast<std::streamsize>(compressed.size()));
    out_file.close();

    if (out_file.fail()) {
        throw std::runtime_error("FAILED TO WRITE BZIP2 OUTPUT DATA");
    }

    cleanup_temp_dir(content.temp_dir, get_name());
    Logger::log(LogLevel::Debug, "FINISHED BZIP2 FINALIZATION", get_name());

    return output_path;
}

} // namespace chisel