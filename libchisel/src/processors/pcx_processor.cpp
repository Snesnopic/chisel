//
// Created by Giuseppe Francione on 05/06/26.
//

#include "../../include/pcx_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/file_utils.hpp"
#include <filesystem>
#include <fstream>
#include <vector>
#include <stdexcept>
#include <cstring>
#include <memory>
#include <algorithm>

namespace chisel {

namespace {

#pragma pack(push, 1)
struct PcxHeader {
    uint8_t identifier;      // 0x0A
    uint8_t version;         // 5 = VGA palette
    uint8_t encoding;        // 1 = RLE
    uint8_t bits_per_pixel;  // 1, 2, 4, 8
    uint16_t x_min, y_min, x_max, y_max;
    uint16_t h_res, v_res;
    uint8_t palette[48];     // 16-color EGA palette
    uint8_t reserved;        // 0
    uint8_t color_planes;    // 1, 3, 4
    uint16_t bytes_per_line; // Must be even
    uint16_t palette_type;   // 1 = Color/BW, 2 = Grayscale
    uint16_t screen_width, screen_height;
    uint8_t filler[54];
};
#pragma pack(pop)

// a file that doesn't hold the image its header describes: left as it is with a warning
class DamagedPcx final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// a valid header describing a layout this processor doesn't write: left as it is with a note
class UnsupportedPcx final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

/**
 * @brief Canonical PCX RLE encoder mimicking ImageMagick's behavior.
 */
void encode_pcx_rle(const uint8_t* raw_data, const std::size_t length, std::ostream& os) {
    for (size_t i = 0; i < length; ) {
        const uint8_t current = raw_data[i];
        uint8_t count = 1;

        // ImageMagick looks for runs up to 63 bytes
        while (count < 63 && (i + count) < length && raw_data[i + count] == current) {
            count++;
        }

        if (count > 1 || current >= 192) {
            os.put(static_cast<char>(0xC0 | count));
            os.put(static_cast<char>(current));
        } else {
            os.put(static_cast<char>(current));
        }
        i += count;
    }
}

/**
 * @brief Decodes a PCX stream into a raw pixel buffer.
 * @param page_end End of this page's data (for DCX pages sharing one stream); -1 means true end of stream.
 */
std::vector<uint8_t> decode_pcx(std::istream& is, PcxHeader& header, std::vector<uint8_t>& palette,
                                 const std::streamoff page_end = -1) {
    is.read(reinterpret_cast<char*>(&header), sizeof(PcxHeader));
    if (!is || header.identifier != 0x0A) throw DamagedPcx("no PCX header");
    if (header.x_max < header.x_min || header.y_max < header.y_min) throw DamagedPcx("image bounds reversed");

    const std::size_t width = static_cast<size_t>(header.x_max) - header.x_min + 1;
    const std::size_t height = static_cast<size_t>(header.y_max) - header.y_min + 1;
    const std::size_t bpl = header.bytes_per_line;
    const std::size_t planes = header.color_planes;

    Logger::log(LogLevel::Debug, "PCX Dimensions: " + std::to_string(width) + "x" + std::to_string(height) + " planes=" + std::to_string(planes) + " bpl=" + std::to_string(bpl), "PcxProcessor");

    if (planes == 0 || bpl == 0) throw DamagedPcx("no color planes or bytes per line");
    if (planes > 4 || width > 32768 || height > 32768) {
        throw UnsupportedPcx(std::to_string(width) + "x" + std::to_string(height) + " with " + std::to_string(planes) + " planes");
    }
    const std::size_t bits = header.bits_per_pixel;
    if (bits != 1 && bits != 2 && bits != 4 && bits != 8) {
        throw UnsupportedPcx(std::to_string(bits) + " bits per pixel");
    }
    // the bytes of a plane's row that hold pixels; the rest of its bytes_per_line is padding
    const std::size_t used = (width * bits + 7) / 8;
    if (bpl < used) throw DamagedPcx("bytes per line shorter than the pixels");

    // a pair of bytes expands to at most 63, so the data left bounds the image before allocating it
    const std::streamoff start = is.tellg();
    std::streamoff end = page_end;
    if (end < 0) {
        is.seekg(0, std::ios::end);
        end = is.tellg();
        is.seekg(start);
    }
    const std::size_t left = end > start ? static_cast<std::size_t>(end - start) : 0;
    if (height * planes * bpl > 32 * left) throw DamagedPcx("the header promises more pixels than the file holds");

    // one RLE stream for the whole image, as readers decode it: a run may cross the end of a scanline
    std::vector<uint8_t> rows(height * planes * bpl);
    for (std::size_t filled = 0; filled < rows.size(); ) {
        uint8_t b;
        if (!is.read(reinterpret_cast<char*>(&b), 1)) throw DamagedPcx("image data ends early");
        std::size_t count = 1;
        if ((b & 0xC0) == 0xC0) {
            count = b & 0x3F;
            if (!is.read(reinterpret_cast<char*>(&b), 1)) throw DamagedPcx("image data ends early");
        }
        count = std::min(count, rows.size() - filled);
        std::memset(rows.data() + filled, b, count);
        filled += count;
    }
    // the padding at the end of each plane's row isn't image data
    for (std::size_t r = 0; r < height * planes; ++r) {
        std::memset(rows.data() + r * bpl + used, 0, bpl - used);
    }

    // read the 256-color palette from this page's end (page_end), not std::ios::end, which would always land in the last DCX page
    if (header.version == 5 && header.bits_per_pixel == 8 && header.color_planes == 1) {
        const auto current_pos = is.tellg();
        if (page_end < 0) {
            is.seekg(-769, std::ios::end);
        } else {
            is.seekg(page_end - 769);
        }
        uint8_t marker;
        is.read(reinterpret_cast<char*>(&marker), 1);
        if (marker == 0x0C) {
            palette.resize(768);
            is.read(reinterpret_cast<char*>(palette.data()), 768);
        } else {
            is.seekg(current_pos); // Palette not found at end, restore position
        }
    }

    return rows;
}

/**
 * @brief Writes a PCX file to a stream using optimized RLE.
 */
void write_pcx_internal(std::ostream& os, const PcxHeader& orig_header, const std::vector<uint8_t>& rows, const std::vector<uint8_t>& palette, const bool preserve_metadata) {
    PcxHeader header = orig_header;
    
    if (!preserve_metadata) {
        // Zero out filler and other potential metadata areas
        std::memset(header.filler, 0, sizeof(header.filler));
        header.h_res = 72; // Normalize resolution
        header.v_res = 72;
    }

    os.write(reinterpret_cast<const char*>(&header), sizeof(header));

    const std::size_t width = static_cast<size_t>(header.x_max) - header.x_min + 1;
    const std::size_t height = static_cast<size_t>(header.y_max) - header.y_min + 1;
    const std::size_t bpl = header.bytes_per_line;
    const std::size_t planes = header.color_planes;

    Logger::log(LogLevel::Debug, "PCX Dimensions: " + std::to_string(width) + "x" + std::to_string(height) + " planes=" + std::to_string(planes) + " bpl=" + std::to_string(bpl), "PcxProcessor");

    for (size_t y = 0; y < height; ++y) {
        for (size_t p = 0; p < planes; ++p) {
            encode_pcx_rle(rows.data() + (y * planes + p) * bpl, bpl, os);
        }
    }

    if (!palette.empty()) {
        os.put(0x0C);
        os.write(reinterpret_cast<const char*>(palette.data()), static_cast<std::streamsize>(palette.size()));
    }
}

} // namespace

void PcxProcessor::recompress(const std::filesystem::path& input,
                               const std::filesystem::path& output,
                               const ProcessingOptions &options) {
    Logger::log(LogLevel::Debug, "Entering recompress for " + input.string(), get_name());

    try {
        // DCX handling (multi-page)
        std::ifstream is(input, std::ios::binary);
        uint8_t id_buf[4];
        is.read(reinterpret_cast<char*>(id_buf), 4);
        uint32_t dcx_id = read_le32(id_buf);

        if (dcx_id == 0x3ADE68B1) { // DCX Multi-page
            Logger::log(LogLevel::Info, "Processing DCX multi-page container", get_name());
            std::vector<uint32_t> offsets;
            for (int i = 0; i < 1024; ++i) {
                uint8_t off_buf[4];
                is.read(reinterpret_cast<char*>(off_buf), 4);
                uint32_t off = read_le32(off_buf);
                if (off == 0) break;
                offsets.push_back(off);
            }

            std::ofstream os(output, std::ios::binary);
            uint8_t sig_buf[4];
            write_le32(sig_buf, 0x3ADE68B1);
            os.write(reinterpret_cast<const char*>(sig_buf), 4);

            std::vector<uint32_t> new_offsets_placeholder(1024, 0);
            for (uint32_t val : new_offsets_placeholder) {
                uint8_t tmp[4];
                write_le32(tmp, val);
                os.write(reinterpret_cast<const char*>(tmp), 4);
            }

            is.clear();
            is.seekg(0, std::ios::end);
            const std::streamoff input_size = is.tellg();

            std::vector<uint32_t> new_offsets;
            for (std::size_t p = 0; p < offsets.size(); ++p) {
                const uint32_t off = offsets[p];
                const std::streamoff page_end = (p + 1 < offsets.size()) ? offsets[p + 1] : input_size;
                new_offsets.push_back(static_cast<uint32_t>(os.tellp()));
                is.seekg(off);
                PcxHeader h_page;
                std::vector<uint8_t> pal;
                try {
                    auto pix = decode_pcx(is, h_page, pal, page_end);
                    write_pcx_internal(os, h_page, pix, pal, options.preserve_metadata);
                } catch (const DamagedPcx&) {
                    throw;
                } catch (const UnsupportedPcx&) {
                    throw;
                } catch (const std::exception& e) {
                    Logger::log(LogLevel::Error, "DCX page decode failed at offset " + std::to_string(off) + ": " + std::string(e.what()), get_name());
                    // In case of failure, we must maintain the DCX structure integrity or abort
                    throw;
                }
            }

            os.seekp(4);
            for (uint32_t off : new_offsets) {
                uint8_t tmp[4];
                write_le32(tmp, off);
                os.write(reinterpret_cast<const char*>(tmp), 4);
            }
            os.close();
            if (os.fail()) throw std::runtime_error("PcxProcessor: can't write " + output.string());

        } else {
            // Single PCX
            is.seekg(0);
            PcxHeader h;
            std::vector<uint8_t> pal;
            auto pix = decode_pcx(is, h, pal);
        
            std::ofstream os(output, std::ios::binary);
            write_pcx_internal(os, h, pix, pal, options.preserve_metadata);
            os.close();
            if (os.fail()) throw std::runtime_error("PcxProcessor: can't write " + output.string());
        }
    } catch (const DamagedPcx& e) {
        Logger::log(LogLevel::Warning, "Damaged PCX (" + std::string(e.what()) + "), left as is: " + input.string(), get_name());
        std::filesystem::copy_file(input, output, std::filesystem::copy_options::overwrite_existing);
        return;
    } catch (const UnsupportedPcx& e) {
        Logger::log(LogLevel::Info, "PCX layout not supported (" + std::string(e.what()) + "), left as is: " + input.string(), get_name());
        std::filesystem::copy_file(input, output, std::filesystem::copy_options::overwrite_existing);
        return;
    }

    Logger::log(LogLevel::Debug, "Exiting recompress for " + output.string(), get_name());
}

bool PcxProcessor::raw_equal(const std::filesystem::path& a, const std::filesystem::path& b) const {
    // compares pixel data and palette per page, since a wrong palette alone still gives a wrong-colored image
    auto get_all_pages = [](const std::filesystem::path& p) {
        std::vector<std::pair<std::vector<uint8_t>, std::vector<uint8_t>>> pages;
        std::ifstream is(p, std::ios::binary);
        if (!is) return pages;

        uint8_t id_buf[4];
        is.read(reinterpret_cast<char*>(id_buf), 4);
        const uint32_t dcx_id = read_le32(id_buf);

        if (dcx_id == 0x3ADE68B1) { // DCX
            std::vector<uint32_t> offsets;
            for (int i = 0; i < 1024; ++i) {
                uint8_t off_buf[4];
                is.read(reinterpret_cast<char*>(off_buf), 4);
                const uint32_t off = read_le32(off_buf);
                if (off == 0) break;
                offsets.push_back(off);
            }

            is.clear();
            is.seekg(0, std::ios::end);
            const std::streamoff input_size = is.tellg();

            for (std::size_t i = 0; i < offsets.size(); ++i) {
                const std::streamoff page_end = (i + 1 < offsets.size()) ? offsets[i + 1] : input_size;
                is.seekg(offsets[i]);
                PcxHeader h;
                std::vector<uint8_t> pal;
                try {
                    pages.emplace_back(decode_pcx(is, h, pal, page_end), std::move(pal));
                } catch (...) {}
            }
        } else {
            // Single PCX
            is.seekg(0);
            PcxHeader h;
            std::vector<uint8_t> pal;
            try {
                pages.emplace_back(decode_pcx(is, h, pal), std::move(pal));
            } catch (...) {}
        }
        return pages;
    };

    return get_all_pages(a) == get_all_pages(b);
}

std::string PcxProcessor::get_raw_checksum(const std::filesystem::path& /*file_path*/) const {
    return "";
}

} // namespace chisel
