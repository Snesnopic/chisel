#include "../../include/woff_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/file_utils.hpp"
#include "../../include/thread_pool.hpp"
#include "../../include/zopfli_compressor.hpp"
#include <zlib.h>
#include <atomic>
#include <functional>
#include <optional>
#include <fstream>
#include <algorithm>
#include <vector>
#include <stdexcept>
#include <cstring>


namespace chisel {

static std::vector<uint8_t> inflate_zlib(const uint8_t* src, const std::size_t src_len, const std::size_t expected_len) {
    // deflate expands at most about 1032 to 1, so a larger size is a damaged header, not a buffer to allocate
    if (expected_len / 1032 > src_len) throw std::runtime_error("size beyond what the zlib data can inflate to");
    std::vector<uint8_t> uncompressed(expected_len);
    auto dest_len = static_cast<uLongf>(expected_len);
    
    const int res = uncompress(uncompressed.data(), &dest_len, src, static_cast<uLong>(src_len));
    if (res != Z_OK) {
        throw std::runtime_error("zlib decompression failed with code: " + std::to_string(res));
    }
    if (dest_len != expected_len) {
        throw std::runtime_error("WOFF table size mismatch: expected " + std::to_string(expected_len) + " got " + std::to_string(dest_len));
    }
    
    return uncompressed;
}

static std::vector<uint8_t> deflate_zlib(const std::vector<uint8_t>& uncompressed) {
    z_stream strm{};
    if (deflateInit(&strm, Z_BEST_COMPRESSION) != Z_OK) {
        throw std::runtime_error("failed to init zlib");
    }

    std::vector<uint8_t> compressed;
    std::vector<uint8_t> out_buf(32768); // 32KB buffer

    strm.next_in = const_cast<uint8_t*>(uncompressed.data());
    strm.avail_in = static_cast<uInt>(uncompressed.size());

    int ret;
    do {
        strm.next_out = out_buf.data();
        strm.avail_out = static_cast<uInt>(out_buf.size());
        
        ret = deflate(&strm, Z_FINISH);
        
        const std::size_t have = out_buf.size() - strm.avail_out;
        if (have > 0) {
            compressed.insert(compressed.end(), out_buf.data(), out_buf.data() + have);
        }
    } while (strm.avail_out == 0);

    deflateEnd(&strm);
    
    if (ret != Z_STREAM_END) {
        throw std::runtime_error("zlib compression did not complete");
    }
    
    return compressed;
}

// the smaller of zlib 9 and zopfli, both zlib streams as woff wants them
static std::vector<uint8_t> best_zlib(const std::vector<uint8_t>& raw, const ProcessingOptions& options) {
    auto best = deflate_zlib(raw);
    const auto iterations = static_cast<unsigned>(raw.size() < 200000 ? options.iterations : options.iterations_large);
    if (auto z = ZopfliCompressor::compress(raw, iterations, ZopfliFormat::ZLIB); !z.empty() && z.size() < best.size()) {
        best.assign(z.begin(), z.end());
    }
    return best;
}

namespace {

struct WoffTable {
    uint32_t tag = 0, orig_len = 0, checksum = 0;
    std::vector<uint8_t> bytes; ///< as stored: zlib when shorter than orig_len, else the table itself
};

void run_parallel(const std::size_t n, const std::function<void(std::size_t)>& body) {
    if (ThreadPool* pool = ThreadPool::current()) {
        pool->parallel_for(n, body);
    } else {
        for (std::size_t i = 0; i < n; ++i) body(i);
    }
}

} // namespace

void WoffProcessor::recompress(const std::filesystem::path& input_path,
                               const std::filesystem::path& output_path, const ProcessingOptions& options) {
    Logger::log(LogLevel::Debug, "starting woff recompression for " + input_path.string(), get_name());

    const auto data = read_file(input_path);

    // a table that doesn't fit the file or doesn't inflate to its size is damage
    const auto damaged = [&](const std::string& why) {
        Logger::log(LogLevel::Warning, "Damaged WOFF (" + why + "), left as is: " + input_path.filename().string(), get_name());
        if (!write_file(output_path, data)) throw std::runtime_error("can't write " + output_path.string());
    };

    // the WOFF header is 44 bytes
    if (data.size() < 44 || read_be32(data.data()) != 0x774F4646) {
        damaged("no WOFF header");
        return;
    }

    uint16_t num_tables = read_be16(data.data() + 12);
    if (data.size() < 44 + static_cast<std::size_t>(num_tables) * 20) {
        damaged("table directory runs past the end");
        return;
    }

    std::vector<uint8_t> new_woff;
    new_woff.insert(new_woff.end(), data.begin(), data.begin() + 44);

    constexpr std::size_t dir_offset = 44;
    new_woff.resize(44 + num_tables * 20);

    auto current_offset = static_cast<uint32_t>(new_woff.size());

    std::vector<WoffTable> tables(num_tables);
    for (uint16_t i = 0; i < num_tables; ++i) {
        const std::size_t entry_pos = dir_offset + i * 20;
        const uint32_t offset = read_be32(data.data() + entry_pos + 4);
        const uint32_t comp_len = read_be32(data.data() + entry_pos + 8);
        WoffTable& t = tables[i];
        t.tag = read_be32(data.data() + entry_pos);
        t.orig_len = read_be32(data.data() + entry_pos + 12);
        t.checksum = read_be32(data.data() + entry_pos + 16);
        if (static_cast<uint64_t>(offset) + comp_len > data.size() || comp_len > t.orig_len) {
            damaged("table out of bounds");
            return;
        }
        t.bytes.assign(data.begin() + offset, data.begin() + offset + comp_len);
    }
    std::atomic<bool> broken{false};
    run_parallel(tables.size(), [&](const std::size_t i) {
        WoffTable& t = tables[i];
        std::vector<uint8_t> raw;
        try {
            raw = t.bytes.size() < t.orig_len ? inflate_zlib(t.bytes.data(), t.bytes.size(), t.orig_len) : t.bytes;
        } catch (const std::runtime_error&) {
            broken = true;
            return;
        }
        // the stored bytes stay unless zlib 9 or zopfli beat them
        if (auto z = best_zlib(raw, options); z.size() < t.bytes.size()) t.bytes = std::move(z);
    });
    if (broken) {
        damaged("table doesn't inflate");
        return;
    }

    try {
        for (uint16_t i = 0; i < num_tables; ++i) {
            const std::size_t entry_pos = dir_offset + i * 20;
            const WoffTable& t = tables[i];
            const auto final_comp_len = static_cast<uint32_t>(t.bytes.size());
            const uint32_t padded_len = align4(final_comp_len);

            uint8_t entry[20];
            write_be32(entry, t.tag);
            write_be32(entry + 4, current_offset);
            write_be32(entry + 8, final_comp_len);
            write_be32(entry + 12, t.orig_len);
            write_be32(entry + 16, t.checksum);
            memcpy(new_woff.data() + entry_pos, entry, 20);

            new_woff.insert(new_woff.end(), t.bytes.begin(), t.bytes.end());
            if (padded_len > final_comp_len) {
                new_woff.insert(new_woff.end(), padded_len - final_comp_len, 0);
            }
            current_offset += padded_len;
        }

        const uint32_t orig_meta_offset = read_be32(data.data() + 24);
        const uint32_t orig_meta_length = read_be32(data.data() + 28);
        const uint32_t orig_meta_orig_length = read_be32(data.data() + 32);
        const uint32_t orig_priv_offset = read_be32(data.data() + 36);
        const uint32_t orig_priv_length = read_be32(data.data() + 40);

        if (!options.preserve_metadata) {
            // correct WOFF header offsets for metadata and private data
            write_be32(new_woff.data() + 24, 0); // metaOffset
            write_be32(new_woff.data() + 28, 0); // metaLength
            write_be32(new_woff.data() + 32, 0); // metaOrigLength
            write_be32(new_woff.data() + 36, 0); // privOffset
            write_be32(new_woff.data() + 40, 0); // privLength
        } else {
            // the metadata block is zlib-compressed xml and gets the tables' treatment; private data is
            // never compressed, so it's copied as it is
            if (orig_meta_offset != 0 && orig_meta_length != 0 &&
                static_cast<uint64_t>(orig_meta_offset) + orig_meta_length <= data.size()) {
                const uint32_t new_meta_offset = current_offset;
                std::vector<uint8_t> meta(data.begin() + orig_meta_offset, data.begin() + orig_meta_offset + orig_meta_length);
                try {
                    if (auto z = best_zlib(inflate_zlib(meta.data(), meta.size(), orig_meta_orig_length), options);
                        z.size() < meta.size()) {
                        meta = std::move(z);
                    }
                } catch (const std::runtime_error&) {
                    // metadata that doesn't inflate is kept as it was
                }
                new_woff.insert(new_woff.end(), meta.begin(), meta.end());
                current_offset += static_cast<uint32_t>(meta.size());

                write_be32(new_woff.data() + 24, new_meta_offset);
                write_be32(new_woff.data() + 28, static_cast<uint32_t>(meta.size()));
                write_be32(new_woff.data() + 32, orig_meta_orig_length);
            } else {
                write_be32(new_woff.data() + 24, 0);
                write_be32(new_woff.data() + 28, 0);
                write_be32(new_woff.data() + 32, 0);
            }

            if (orig_priv_offset != 0 && orig_priv_length != 0 &&
                static_cast<uint64_t>(orig_priv_offset) + orig_priv_length <= data.size()) {
                // privOffset must land on a four-byte boundary
                const uint32_t padded_offset = align4(current_offset);
                if (padded_offset > current_offset) {
                    new_woff.insert(new_woff.end(), padded_offset - current_offset, 0);
                    current_offset = padded_offset;
                }

                const uint32_t new_priv_offset = current_offset;
                new_woff.insert(new_woff.end(), data.begin() + orig_priv_offset,
                                 data.begin() + orig_priv_offset + orig_priv_length);
                current_offset += orig_priv_length;

                write_be32(new_woff.data() + 36, new_priv_offset);
                write_be32(new_woff.data() + 40, orig_priv_length);
            } else {
                write_be32(new_woff.data() + 36, 0);
                write_be32(new_woff.data() + 40, 0);
            }
        }

        // update header length (must run last: metadata/private blocks above extend the file)
        write_be32(new_woff.data() + 8, current_offset);

        if (!write_file(output_path, new_woff)) throw std::runtime_error("can't write " + output_path.string());

    } catch (const std::exception& e) {
        // a partial output would look like a smaller file
        std::error_code ec;
        std::filesystem::remove(output_path, ec);
        Logger::log(LogLevel::Error, "failed to recompress woff: " + std::string(e.what()), get_name());
        throw;
    }
}

bool WoffProcessor::raw_equal(const std::filesystem::path& a, const std::filesystem::path& b) const {
    try {
        const auto data_a = read_file(a);
        const auto data_b = read_file(b);

        if (data_a.size() < 44 || data_b.size() < 44) return false;
        
        const uint16_t num_tables_a = read_be16(data_a.data() + 12);
        const uint16_t num_tables_b = read_be16(data_b.data() + 12);
        
        if (num_tables_a != num_tables_b) return false;
        // a damaged file is copied as it is, so the directory and tables may run past its end
        const uint64_t directory_end = 44 + uint64_t{num_tables_a} * 20;
        if (directory_end > data_a.size() || directory_end > data_b.size()) return false;

        // compare uncompressed tables one by one
        for (uint16_t i = 0; i < num_tables_a; ++i) {
            const std::size_t entry_a = 44 + i * 20;
            const std::size_t entry_b = 44 + i * 20;

            if (read_be32(data_a.data() + entry_a) != read_be32(data_b.data() + entry_b)) return false; // Tags must match
            
            const uint32_t orig_len_a = read_be32(data_a.data() + entry_a + 12);
            const uint32_t orig_len_b = read_be32(data_b.data() + entry_b + 12);
            if (orig_len_a != orig_len_b) return false;

            const uint32_t comp_len_a = read_be32(data_a.data() + entry_a + 8);
            const uint32_t comp_len_b = read_be32(data_b.data() + entry_b + 8);
            const uint32_t offset_a = read_be32(data_a.data() + entry_a + 4);
            const uint32_t offset_b = read_be32(data_b.data() + entry_b + 4);

            const auto stored_a = std::min(comp_len_a, orig_len_a), stored_b = std::min(comp_len_b, orig_len_b);
            if (uint64_t{offset_a} + stored_a > data_a.size() || uint64_t{offset_b} + stored_b > data_b.size()) return false;

            std::vector<uint8_t> table_a;
            if (comp_len_a < orig_len_a) table_a = inflate_zlib(data_a.data() + offset_a, comp_len_a, orig_len_a);
            else table_a.assign(data_a.begin() + offset_a, data_a.begin() + offset_a + orig_len_a);

            std::vector<uint8_t> table_b;
            if (comp_len_b < orig_len_b) table_b = inflate_zlib(data_b.data() + offset_b, comp_len_b, orig_len_b);
            else table_b.assign(data_b.begin() + offset_b, data_b.begin() + offset_b + orig_len_b);

            if (table_a != table_b) return false;
        }

        // metadata kept on both sides must say the same
        const auto meta = [](const std::vector<uint8_t>& d) -> std::optional<std::vector<uint8_t>> {
            const uint32_t offset = read_be32(d.data() + 24), length = read_be32(d.data() + 28);
            if (offset == 0 || length == 0 || static_cast<uint64_t>(offset) + length > d.size()) return std::nullopt;
            try {
                return inflate_zlib(d.data() + offset, length, read_be32(d.data() + 32));
            } catch (const std::runtime_error&) {
                return std::nullopt;
            }
        };
        const auto meta_a = meta(data_a);
        const auto meta_b = meta(data_b);
        if (meta_a && meta_b && *meta_a != *meta_b) return false;

        return true;
    } catch (...) {
        return false;
    }
}

} // namespace chisel