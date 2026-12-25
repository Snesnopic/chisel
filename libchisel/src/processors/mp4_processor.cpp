//
// Created by Giuseppe Francione on 25/08/26.
//

#include "../../include/mp4_processor.hpp"
#include "../../include/c2pa_manifest.hpp"
#include "../../include/logger.hpp"
#include "../../include/audio_metadata_util.hpp"
#include "../../include/sparse_rewrite_util.hpp"
#include "../utils/aac_config.hpp"
#include "../utils/alac_config.hpp"
#include "../utils/lossless_steps.hpp"
#include "../utils/mp4_audio.hpp"
#include "../utils/mp4_boxes.hpp"
#include "../utils/video_config.hpp"
#include "file_utils.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace chisel {
namespace fs = std::filesystem;

namespace {

using mp4::Box;
using mp4::parse_boxes;
using DamagedMp4 = mp4::Damaged;

// Plans every byte-range removal and offset patch needed to strip padding
// (and, unless preserving metadata, udta/meta) from an MP4/QuickTime file.
class Mp4CleanupPlan {
public:
    bool has_fragments = false;
    // file offsets nothing here patches: no byte may move
    bool has_fixed_offsets = false;
    std::vector<std::pair<uint64_t, uint64_t>> removed_ranges; // (start, length), unsorted until finalize()
    std::vector<std::pair<uint64_t, uint64_t>> size_patches;   // (size-field pos, new value)
    std::vector<bool> size_patch_is64;                         // parallel to size_patches

    struct StcoInfo {
        uint64_t entries_pos = 0;
        uint32_t entry_count = 0;
        bool is64 = false;
    };
    std::vector<StcoInfo> stco_list;

    void scan(std::ifstream& in, uint64_t file_size, bool preserve_metadata) {
        preserve_metadata_ = preserve_metadata;

        const auto top = parse_boxes(in, 0, file_size);
        for (const auto& box : top) {
            if (box.fourcc == "moof") has_fragments = true;
        }
        if (has_fragments) return;

        std::vector<Box> ancestors;
        for (const auto& box : top) {
            if (is_padding(in, box)) {
                remove_box(box, ancestors);
            } else if (box.fourcc == "meta" && !preserve_metadata_) {
                remove_box(box, ancestors);
            } else if (box.fourcc == "moov") {
                ancestors.push_back(box);
                scan_moov(in, box, ancestors);
                ancestors.pop_back();
            }
            // ftyp, mdat, and anything unrecognized: left untouched.
        }

        if (removed_ranges.empty()) return;
        std::sort(removed_ranges.begin(), removed_ranges.end());
        std::vector<uint64_t> tables;
        for (const auto& stco : stco_list) tables.push_back(stco.entries_pos);
        has_fixed_offsets = mp4::has_fixed_offsets(in, top, file_size, removed_ranges, std::move(tables));
        if (has_fixed_offsets) {
            removed_ranges.clear();
            return;
        }
        finalize();
    }

private:
    bool preserve_metadata_ = true;
    std::map<uint64_t, uint64_t> size_decrements_; // keyed by ancestor.start
    std::map<uint64_t, Box> container_by_start_;

    // cameras keep gps logs and other data in free and skip boxes: only zeros are padding
    bool is_padding(std::ifstream& in, const Box& box) const {
        if (box.fourcc != "free" && box.fourcc != "skip" && box.fourcc != "wide") return false;
        return !preserve_metadata_ || SparseRewriteUtil::all_zero(in, box.payload_start(), box.payload_size());
    }

    void remove_box(const Box& box, const std::vector<Box>& ancestors) {
        removed_ranges.emplace_back(box.start, box.total_size);
        for (const auto& ancestor : ancestors) {
            size_decrements_[ancestor.start] += box.total_size;
            container_by_start_.emplace(ancestor.start, ancestor);
        }
    }

    void scan_moov(std::ifstream& in, const Box& moov, std::vector<Box>& ancestors) {
        const auto children = parse_boxes(in, moov.payload_start(), moov.payload_start() + moov.payload_size());
        for (const auto& child : children) {
            if (is_padding(in, child)) {
                remove_box(child, ancestors);
            } else if ((child.fourcc == "udta" || child.fourcc == "meta" || child.fourcc == "gps ") && !preserve_metadata_) {
                remove_box(child, ancestors);
            } else if (child.fourcc == "trak") {
                ancestors.push_back(child);
                scan_trak(in, child, ancestors);
                ancestors.pop_back();
            }
        }
    }

    void scan_trak(std::ifstream& in, const Box& trak, std::vector<Box>& ancestors) {
        const auto children = parse_boxes(in, trak.payload_start(), trak.payload_start() + trak.payload_size());
        for (const auto& child : children) {
            if (is_padding(in, child)) {
                remove_box(child, ancestors);
            } else if (child.fourcc == "udta" && !preserve_metadata_) {
                remove_box(child, ancestors);
            } else if (child.fourcc == "mdia") {
                ancestors.push_back(child);
                scan_mdia(in, child, ancestors);
                ancestors.pop_back();
            }
        }
    }

    void scan_mdia(std::ifstream& in, const Box& mdia, std::vector<Box>& ancestors) {
        const auto children = parse_boxes(in, mdia.payload_start(), mdia.payload_start() + mdia.payload_size());
        for (const auto& child : children) {
            if (child.fourcc == "minf") {
                ancestors.push_back(child);
                scan_minf(in, child);
                ancestors.pop_back();
            }
        }
    }

    void scan_minf(std::ifstream& in, const Box& minf) {
        const auto children = parse_boxes(in, minf.payload_start(), minf.payload_start() + minf.payload_size());
        for (const auto& child : children) {
            if (child.fourcc == "stbl") {
                scan_stbl(in, child);
            }
        }
    }

    void scan_stbl(std::ifstream& in, const Box& stbl) {
        const auto children = parse_boxes(in, stbl.payload_start(), stbl.payload_start() + stbl.payload_size());
        for (const auto& child : children) {
            if (child.fourcc != "stco" && child.fourcc != "co64") continue;

            uint8_t hdr[8];
            in.seekg(static_cast<std::streamoff>(child.payload_start()));
            in.read(reinterpret_cast<char*>(hdr), 8);
            if (!in || child.payload_size() < 8) throw DamagedMp4("truncated " + child.fourcc + " header");

            StcoInfo info;
            info.entries_pos = child.payload_start() + 8;
            info.entry_count = read_be32(hdr + 4);
            info.is64 = (child.fourcc == "co64");
            // every entry is patched one by one: a count the box can't hold would run billions of reads
            if (info.entry_count > (child.payload_size() - 8) / (info.is64 ? 8 : 4)) {
                throw DamagedMp4(child.fourcc + " entries past the end of the box");
            }
            stco_list.push_back(info);
        }
    }

    void finalize() {
        for (const auto& [start, decrement] : size_decrements_) {
            const Box& box = container_by_start_.at(start);
            if (!box.explicit_size) continue; // size==0: self-correcting via truncation
            const uint64_t new_size = box.total_size - decrement;
            if (box.header_size == 16) {
                size_patches.emplace_back(box.start + 8, new_size);
                size_patch_is64.push_back(true);
            } else {
                size_patches.emplace_back(box.start, new_size);
                size_patch_is64.push_back(false);
            }
        }
    }
};

void apply_patches(const fs::path& output, const Mp4CleanupPlan& plan) {
    std::fstream out(output, std::ios::binary | std::ios::in | std::ios::out);
    if (!out) throw std::runtime_error("mp4: cannot reopen output for patching");

    for (size_t i = 0; i < plan.size_patches.size(); ++i) {
        const auto [pos, value] = plan.size_patches[i];
        uint8_t buf[8];
        if (plan.size_patch_is64[i]) write_be64(buf, value);
        else write_be32(buf, static_cast<uint32_t>(value));
        out.seekp(static_cast<std::streamoff>(SparseRewriteUtil::shift(plan.removed_ranges, pos)));
        out.write(reinterpret_cast<char*>(buf), plan.size_patch_is64[i] ? 8 : 4);
    }

    for (const auto& stco : plan.stco_list) {
        const int width = stco.is64 ? 8 : 4;
        for (uint32_t i = 0; i < stco.entry_count; ++i) {
            const uint64_t entry_pos = stco.entries_pos + static_cast<uint64_t>(i) * static_cast<uint64_t>(width);
            out.seekg(static_cast<std::streamoff>(SparseRewriteUtil::shift(plan.removed_ranges, entry_pos)));
            uint8_t buf[8];
            out.read(reinterpret_cast<char*>(buf), width);
            const uint64_t value = stco.is64 ? read_be64(buf) : read_be32(buf);
            const uint64_t new_value = SparseRewriteUtil::shift(plan.removed_ranges, value);

            uint8_t out_buf[8];
            if (stco.is64) write_be64(out_buf, new_value);
            else write_be32(out_buf, static_cast<uint32_t>(new_value));
            out.seekp(static_cast<std::streamoff>(SparseRewriteUtil::shift(plan.removed_ranges, entry_pos)));
            out.write(reinterpret_cast<char*>(out_buf), width);
        }
    }
    out.close();
    if (out.fail()) throw std::runtime_error("mp4: failed while patching offsets");
}

// Concatenated byte length of every top-level mdat, used by raw_equal().
struct MdatSummary {
    std::vector<std::pair<uint64_t, uint64_t>> ranges; // (payload_start, payload_size)
    uint32_t track_count = 0;
    std::vector<uint32_t> sample_counts;
};

MdatSummary summarize(const fs::path& path) {
    MdatSummary summary;
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("mp4: cannot open " + path.string());
    in.seekg(0, std::ios::end);
    const auto file_size = static_cast<uint64_t>(in.tellg());
    in.seekg(0);

    const auto top = parse_boxes(in, 0, file_size);
    for (const auto& box : top) {
        if (box.fourcc == "mdat") {
            summary.ranges.emplace_back(box.payload_start(), box.payload_size());
        } else if (box.fourcc == "moov") {
            const auto moov_children = parse_boxes(in, box.payload_start(), box.payload_start() + box.payload_size());
            for (const auto& mc : moov_children) {
                if (mc.fourcc != "trak") continue;
                summary.track_count++;
                const auto trak_children = parse_boxes(in, mc.payload_start(), mc.payload_start() + mc.payload_size());
                for (const auto& tc : trak_children) {
                    if (tc.fourcc != "mdia") continue;
                    const auto mdia_children = parse_boxes(in, tc.payload_start(), tc.payload_start() + tc.payload_size());
                    for (const auto& mdc : mdia_children) {
                        if (mdc.fourcc != "minf") continue;
                        const auto minf_children = parse_boxes(in, mdc.payload_start(), mdc.payload_start() + mdc.payload_size());
                        for (const auto& mnc : minf_children) {
                            if (mnc.fourcc != "stbl") continue;
                            const auto stbl_children = parse_boxes(in, mnc.payload_start(), mnc.payload_start() + mnc.payload_size());
                            for (const auto& sc : stbl_children) {
                                if (sc.fourcc != "stsz" && sc.fourcc != "stz2") continue;
                                uint8_t hdr[12];
                                in.seekg(static_cast<std::streamoff>(sc.payload_start()));
                                in.read(reinterpret_cast<char*>(hdr), 12);
                                if (!in) throw std::runtime_error("mp4: truncated stsz/stz2 header");
                                summary.sample_counts.push_back(read_be32(hdr + 8));
                            }
                        }
                    }
                }
            }
        }
    }
    return summary;
}

bool mdat_bytes_equal(const fs::path& a, const fs::path& b, const MdatSummary& sa, const MdatSummary& sb) {
    uint64_t total_a = 0, total_b = 0;
    for (const auto& [_, len] : sa.ranges) total_a += len;
    for (const auto& [_, len] : sb.ranges) total_b += len;
    if (total_a != total_b) return false;

    std::ifstream fa(a, std::ios::binary), fb(b, std::ios::binary);
    if (!fa || !fb) return false;

    std::vector<char> bufa(1 << 20), bufb(1 << 20);
    size_t ia = 0, ib = 0;
    uint64_t off_a = sa.ranges.empty() ? 0 : sa.ranges[0].first;
    uint64_t off_b = sb.ranges.empty() ? 0 : sb.ranges[0].first;
    uint64_t remaining_a = sa.ranges.empty() ? 0 : sa.ranges[0].second;
    uint64_t remaining_b = sb.ranges.empty() ? 0 : sb.ranges[0].second;
    uint64_t left = total_a;

    while (left > 0) {
        if (remaining_a == 0) {
            off_a = sa.ranges[++ia].first;
            remaining_a = sa.ranges[ia].second;
        }
        if (remaining_b == 0) {
            off_b = sb.ranges[++ib].first;
            remaining_b = sb.ranges[ib].second;
        }
        const auto chunk = std::min<uint64_t>({bufa.size(), remaining_a, remaining_b, left});
        fa.seekg(static_cast<std::streamoff>(off_a));
        fb.seekg(static_cast<std::streamoff>(off_b));
        fa.read(bufa.data(), static_cast<std::streamsize>(chunk));
        fb.read(bufb.data(), static_cast<std::streamsize>(chunk));
        if (!fa || !fb) return false;
        if (std::memcmp(bufa.data(), bufb.data(), chunk) != 0) return false;

        off_a += chunk; remaining_a -= chunk;
        off_b += chunk; remaining_b -= chunk;
        left -= chunk;
    }
    return true;
}

/**
 * @brief Whether a fragmented file isn't laid out for streaming: players fetch the fragments of one that is by their
 * place in the file, which a playlist or an index gives.
 */
bool may_defragment(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    in.seekg(0, std::ios::end);
    const auto file_size = static_cast<uint64_t>(in.tellg());
    try {
        for (const auto& box : parse_boxes(in, 0, file_size)) {
            if (box.fourcc == "sidx" || box.fourcc == "styp") return false;
            if (box.fourcc != "ftyp") continue;
            std::vector<char> brands(static_cast<size_t>(std::min<uint64_t>(box.payload_size(), 1024)));
            in.seekg(static_cast<std::streamoff>(box.payload_start()));
            if (!in.read(brands.data(), static_cast<std::streamsize>(brands.size()))) return false;
            for (size_t i = 0; i + 4 <= brands.size(); i += 4) {
                const std::string_view brand(brands.data() + i, 4);
                if (brand == "dash" || brand.starts_with("cmf") || brand == "msdh" || brand == "msix" || brand == "isml" || brand == "piff") return false;
            }
        }
    } catch (const DamagedMp4&) {
        return false;
    }
    return true;
}

/// @brief What clean_container() would take out of a file.
Mp4CleanupPlan plan_cleanup(const fs::path& path, const bool preserve_metadata, uint64_t& file_size) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("Mp4Processor: cannot open " + path.string());
    in.seekg(0, std::ios::end);
    file_size = static_cast<uint64_t>(in.tellg());
    in.seekg(0);
    Mp4CleanupPlan plan;
    plan.scan(in, file_size, preserve_metadata);
    uint64_t removed = 0;
    for (const auto& [start, length] : plan.removed_ranges) removed += length;
    if (removed >= file_size) throw DamagedMp4("nothing but padding or metadata");
    return plan;
}

/**
 * @brief Writes a copy of an MP4 file without the bytes that aren't needed; false when there are none.
 */
bool clean_container(const fs::path& input, const fs::path& output, const bool preserve_metadata, const std::string_view tag) {
    uint64_t file_size = 0;
    Mp4CleanupPlan plan;
    try {
        plan = plan_cleanup(input, preserve_metadata, file_size);
    } catch (const DamagedMp4& e) {
        Logger::log(LogLevel::Warning, "Damaged MP4 (" + std::string(e.what()) + "), container left as is: " + input.string(), tag);
        return false;
    }
    if (plan.has_fragments) {
        Logger::log(LogLevel::Info, "Fragmented MP4, container left as is: " + input.string(), tag);
        return false;
    }
    if (plan.has_fixed_offsets) {
        Logger::log(LogLevel::Info, "MP4 with file offsets chisel can't update, container left as is: " + input.string(), tag);
    }
    if (plan.removed_ranges.empty()) return false;

    fs::path target = output;
    if (input == output) target += ".clean";
    {
        std::ifstream in(input, std::ios::binary);
        std::ofstream out(target, std::ios::binary | std::ios::trunc);
        if (!in || !out) throw std::runtime_error("Mp4Processor: cannot open " + target.string() + " for writing");
        SparseRewriteUtil::stream_copy_with_skips(in, out, file_size, plan.removed_ranges);
    }
    apply_patches(target, plan);
    if (target != output) fs::rename(target, output);
    return true;
}

bool same_media(const fs::path& a, const fs::path& b) {
    const auto sa = summarize(a);
    const auto sb = summarize(b);
    return sa.track_count == sb.track_count && sa.sample_counts == sb.sample_counts && mdat_bytes_equal(a, b, sa, sb);
}

/// @brief What's done to a file, in order; each tool leaves alone the files it can't handle or make smaller.
std::vector<LosslessStep> mp4_steps(const ProcessingOptions& options, const std::string_view tag) {
    const bool preserve_metadata = options.preserve_metadata;
    std::vector<LosslessStep> steps;
    steps.push_back(video_clean_step(tag, may_defragment));
    steps.push_back({.run = [=](const fs::path& input, const fs::path& output) { return clean_container(input, output, preserve_metadata, tag); },
                     .same = same_media});
    steps.push_back(video_cabac_step(tag));
    steps.push_back({.run = [tag](const fs::path& input, const fs::path& output) {
                         aacpacker::Stats stats;
                         if (!aacpacker::pack_file(input, output, aac_config(tag), &stats) || stats.frames_shrunk == 0) return false;
                         Logger::log(LogLevel::Info, "AAC: " + std::to_string(stats.input_bytes) + " -> " + std::to_string(stats.output_bytes) + " bytes, " +
                                     std::to_string(stats.frames_skipped) + " of " + std::to_string(stats.frames_total) + " frames not read: " + input.string(), tag);
                         return true;
                     },
                     .same = [tag](const fs::path& a, const fs::path& b) { return aacpacker::verify_equal(a, b, aac_config(tag).on_message); }});
    steps.push_back({.run = [tag](const fs::path& input, const fs::path& output) {
                         alacout::Stats stats;
                         if (!alacout::pack_file(input, output, alac_config(tag), &stats) || stats.packets_shrunk == 0) return false;
                         Logger::log(LogLevel::Info, "ALAC: " + std::to_string(stats.packet_bytes_in) + " -> " + std::to_string(stats.packet_bytes_out) + " bytes, " +
                                     std::to_string(stats.packets_skipped) + " of " + std::to_string(stats.packets_total) + " packets not decoded: " + input.string(), tag);
                         return true;
                     },
                     .same = [tag](const fs::path& a, const fs::path& b) { return alacout::verify_equal(a, b, alac_config(tag)); }});
    // last, so that checking a file doesn't encode its FLAC tracks again
    steps.push_back(mp4_audio_step(options, tag));
    return steps;
}

} // namespace

void Mp4Processor::recompress(const fs::path& input,
                              const fs::path& output, const ProcessingOptions &options) {
    Logger::log(LogLevel::Debug, "Entering recompress for " + input.string(), get_name());

    run_steps(mp4_steps(options, get_name()), input, output);

    Logger::log(LogLevel::Debug, "Exiting recompress for " + output.string(), get_name());
}

std::optional<ExtractedContent> Mp4Processor::prepare_extraction(const fs::path& input_path) {
    return AudioMetadataUtil::prepareCoverExtraction(input_path, "mp4-processor", get_name());
}

fs::path Mp4Processor::finalize_extraction(const ExtractedContent &content, const ProcessingOptions &) {
    return AudioMetadataUtil::finalizeCoverExtraction(content, get_name());
}

bool Mp4Processor::raw_equal(const fs::path& a, const fs::path& b) const {
    try {
        // metadata still there tells it was kept; without any, both ways give the same file
        ProcessingOptions options;
        options.preserve_metadata = [&] {
            uint64_t size = 0;
            try {
                return !plan_cleanup(b, false, size).removed_ranges.empty();
            } catch (const DamagedMp4&) {
                return true;
            }
        }();
        return same_media(a, b) || same_after_steps(mp4_steps(options, get_name()), a, b, get_name());
    } catch (const std::exception& e) {
        Logger::log(LogLevel::Warning, std::string("raw_equal: ") + e.what(), get_name());
        return false;
    }
}

bool Mp4Processor::is_signed(const std::filesystem::path& file_path) const {
    return c2pa::bmff_has_manifest(file_path);
}

} // namespace chisel
