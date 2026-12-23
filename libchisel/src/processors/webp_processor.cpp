//
// Created by Giuseppe Francione on 19/10/25.
//

#include "../../include/webp_processor.hpp"
#include "../../include/c2pa_manifest.hpp"
#include "../../include/jpeg_structure.hpp"
#include "../../include/logger.hpp"
#include "../../include/thread_pool.hpp"
#include <webp/decode.h>
#include <webp/encode.h>
#include <webp/mux.h>
#include <webp/demux.h>
#include "src/dsp/lossless.h"
#include "src/utils/thread_utils.h"
#include <stdexcept>
#include <vector>
#include <fstream>
#include <cstdint>
#include <cstring>
#include <array>
#include <algorithm>
#include <optional>
#include <map>
#include <string>
#include <utility>
#include "../../include/file_utils.hpp"

// stands in for libwebp's WebPReportProgress in the lossless encoder (see CMakeLists.txt): the picture of its
// second worker has no progress hook, so a stop would wait for that worker to finish
extern "C" int chisel_webp_report_progress(const WebPPicture* const picture, const int percent, int* const last_percent) {
    if (last_percent == nullptr || percent == *last_percent) return 1;
    *last_percent = percent;
    if (!chisel::stop_requested()) return 1;
    auto* stopped = const_cast<WebPPicture*>(picture);
    if (stopped->error_code == VP8_ENC_OK) stopped->error_code = VP8_ENC_ERROR_USER_ABORT;
    return 0;
}

// the entropy function of histogram_enc.c (see CMakeLists.txt): after a stop no merge pays, so clustering soon ends
static void webp_combined_entropy(const uint32_t x[], const uint32_t y[], const int length,
                                  VP8LBitEntropy* const entropy, VP8LStreaks* const stats) {
    if (!chisel::stop_requested()) {
        VP8LGetCombinedEntropyUnrefined(x, y, length, entropy, stats);
        return;
    }
    *stats = {};
    VP8LBitEntropyInit(entropy);
    entropy->nonzeros = 5;
    entropy->entropy = std::uint64_t{1} << 54;
}

extern "C" {
extern VP8LGetCombinedEntropyUnrefinedFunc chisel_webp_combined_entropy;
VP8LGetCombinedEntropyUnrefinedFunc chisel_webp_combined_entropy = webp_combined_entropy;
}

namespace chisel {

namespace {

std::vector<uint8_t> read_file_bytes(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) throw std::runtime_error("cannot open " + path.string());
    const std::streamsize size = file.tellg();
    file.seekg(0, std::ios::beg);
    std::vector<uint8_t> data(static_cast<std::size_t>(size));
    if (size > 0 && !file.read(reinterpret_cast<char*>(data.data()), size)) {
        throw std::runtime_error("failed to read " + path.string());
    }
    return data;
}

void write_webp_data(const std::filesystem::path& output, const WebPData& data) {
    if (!write_file(output, data.bytes, data.size)) throw std::runtime_error("cannot write output file: " + output.string());
}

/**
 * @brief The first ICCP, EXIF and XMP chunks of a RIFF/WEBP file, read without libwebp's muxer, which refuses
 *        some files that decode (a VP8X flag for a chunk that isn't there).
 * @return The chunks, or std::nullopt when a chunk runs past the end of the file.
 */
std::optional<std::map<std::string, WebPData, std::less<>>> source_chunks(const std::vector<uint8_t>& webp) {
    const auto le32 = [&webp](const std::size_t at) {
        return uint32_t{webp[at]} | uint32_t{webp[at + 1]} << 8 | uint32_t{webp[at + 2]} << 16 |
               uint32_t{webp[at + 3]} << 24;
    };
    if (webp.size() < 12 || std::memcmp(webp.data(), "RIFF", 4) != 0 ||
        std::memcmp(webp.data() + 8, "WEBP", 4) != 0) {
        return std::nullopt;
    }
    const std::size_t end = std::min<std::size_t>(webp.size(), std::size_t{8} + le32(4));
    std::map<std::string, WebPData, std::less<>> chunks;
    for (std::size_t pos = 12; pos < end;) {
        if (end - pos < 8) return std::nullopt;
        const std::size_t size = le32(pos + 4);
        if (size > end - pos - 8) return std::nullopt;
        const std::string id(reinterpret_cast<const char*>(webp.data() + pos), 4);
        if (id == "ICCP" || id == "EXIF" || id == "XMP ") {
            chunks.try_emplace(id, WebPData{ .bytes=webp.data() + pos + 8, .size=size });
        }
        pos += 8 + size + (size & 1);
    }
    return chunks;
}

// copies the ICCP chunk from the original into the freshly-assembled mux, and EXIF and XMP with metadata;
// without, EXIF keeps only what changes how the image looks
void copy_webp_metadata(WebPMux* mux, const std::vector<uint8_t>& original, const bool preserve_metadata) {
    const auto chunks = source_chunks(original);
    // recompress checked the container first
    if (!chunks) throw std::runtime_error("WebpProcessor: cannot read the source's chunks");
    const auto set = [&](const char* id, const WebPData& data) {
        if (WebPMuxSetChunk(mux, id, &data, 1) != WEBP_MUX_OK) {
            throw std::runtime_error(std::string("WebpProcessor: cannot carry the ") + id + " chunk over");
        }
    };
    if (const auto it = chunks->find("EXIF"); it != chunks->end()) {
        if (preserve_metadata) {
            set("EXIF", it->second);
        } else if (const auto exif = jpeg::appearance_exif({it->second.bytes, it->second.size}, false)) {
            set("EXIF", WebPData{ .bytes=exif->data(), .size=exif->size() });
        }
    }
    if (const auto it = chunks->find("XMP "); preserve_metadata && it != chunks->end()) set("XMP ", it->second);
    if (const auto it = chunks->find("ICCP"); it != chunks->end()) set("ICCP", it->second);
}

// checks whether every frame of an animated webp is lossless-encoded
bool all_frames_lossless(const WebPData& webp_data) {
    WebPDemuxer* demux = WebPDemux(&webp_data);
    if (!demux) return false;

    bool all_lossless = true;
    WebPIterator iter;
    if (WebPDemuxGetFrame(demux, 1, &iter)) {
        do {
            WebPBitstreamFeatures frame_features;
            if (WebPGetFeatures(iter.fragment.bytes, iter.fragment.size, &frame_features) != VP8_STATUS_OK ||
                frame_features.format != 2) {
                all_lossless = false;
                break;
            }
        } while (WebPDemuxNextFrame(&iter));
        WebPDemuxReleaseIterator(&iter);
    }
    WebPDemuxDelete(demux);
    return all_lossless;
}

// libwebp's workers on chisel's pool: Launch gives one worker half of the attempts and Execute, called next on
// the same thread, does the other half, so both run in there
thread_local WebPWorker* t_launched = nullptr;

void run_hook(WebPWorker* worker) {
    if (worker->hook != nullptr && worker->hook(worker->data1, worker->data2) == 0) worker->had_error = 1;
}

void run_launched() {
    if (WebPWorker* launched = std::exchange(t_launched, nullptr)) {
        run_hook(launched);
        launched->status = OK;
    }
}

void init_worker(WebPWorker* worker) {
    *worker = WebPWorker{};
}

int reset_worker(WebPWorker* worker) {
    worker->status = OK;
    worker->had_error = 0;
    return 1;
}

int sync_worker(WebPWorker* worker) {
    if (worker == t_launched) run_launched();
    return worker->had_error == 0 ? 1 : 0;
}

void launch_worker(WebPWorker* worker) {
    run_launched();
    worker->status = WORK;
    t_launched = worker;
}

void execute_worker(WebPWorker* worker) {
    if (t_launched == nullptr) {
        run_hook(worker);
        return;
    }
    const std::array<WebPWorker*, 2> workers{std::exchange(t_launched, nullptr), worker};
    std::array<bool, 2> started{};
    const auto run = [&](const std::size_t i) {
        started[i] = true;
        run_hook(workers[i]);
    };
    try {
        run_parallel(workers.size(), run);
    } catch (...) {
        // no exception may cross libwebp, which needs a result from both; after a stop they give up at once
        for (std::size_t i = 0; i < workers.size(); ++i) {
            if (!started[i]) run(i);
        }
    }
    workers[0]->status = OK;
}

void end_worker(WebPWorker* worker) {
    sync_worker(worker);
    worker->status = NOT_OK;
}

// set before main, since libwebp reads it without a lock
[[maybe_unused]] const int kPoolWorkers = [] {
    const WebPWorkerInterface workers{init_worker, reset_worker, sync_worker, launch_worker, execute_worker, end_worker};
    return WebPSetWorkerInterface(&workers);
}();

bool init_lossless_config(WebPConfig& config) {
    if (!WebPConfigInit(&config) || !WebPConfigLosslessPreset(&config, 9)) return false;
    // libwebp otherwise blanks the colors of fully transparent pixels
    config.exact = 1;
    // same bytes either way: a second worker only makes sense with a thread to run it
    const ThreadPool* pool = ThreadPool::current();
    config.thread_level = pool != nullptr && pool->size() > 1 ? 1 : 0;
    return true;
}

void recompress_static(const std::vector<uint8_t>& input_data,
                       const std::filesystem::path& output,
                       const ProcessingOptions& options) {
    int width = 0, height = 0;
    uint8_t* decoded = WebPDecodeRGBA(input_data.data(), input_data.size(), &width, &height);
    if (!decoded) throw std::runtime_error("WebpProcessor: decode failed");

    WebPConfig config;
    if (!init_lossless_config(config)) {
        WebPFree(decoded);
        throw std::runtime_error("WebpProcessor: WebPConfig init failed");
    }

    WebPPicture picture;
    if (!WebPPictureInit(&picture)) {
        WebPFree(decoded);
        throw std::runtime_error("WebpProcessor: WebPPictureInit failed");
    }
    picture.width = width;
    picture.height = height;
    picture.use_argb = 1; // lossless encoding needs argb, not chroma-subsampled yuv
    if (!WebPPictureImportRGBA(&picture, decoded, width * 4)) {
        WebPPictureFree(&picture);
        WebPFree(decoded);
        throw std::runtime_error("WebpProcessor: WebPPictureImportRGBA failed");
    }
    WebPFree(decoded);

    WebPMemoryWriter writer;
    WebPMemoryWriterInit(&writer);
    picture.writer = WebPMemoryWrite;
    picture.custom_ptr = &writer;

    if (!WebPEncode(&config, &picture)) {
        WebPPictureFree(&picture);
        WebPMemoryWriterClear(&writer);
        check_stop();
        throw std::runtime_error("WebpProcessor: WebPEncode failed");
    }
    WebPPictureFree(&picture);

    WebPData output_image{ .bytes=writer.mem, .size=writer.size };
    WebPMux* mux = WebPMuxCreate(&output_image, 1);
    if (!mux) {
        WebPMemoryWriterClear(&writer);
        throw std::runtime_error("WebpProcessor: WebPMuxCreate failed");
    }

    try {
        copy_webp_metadata(mux, input_data, options.preserve_metadata);
    } catch (...) {
        WebPMuxDelete(mux);
        WebPMemoryWriterClear(&writer);
        throw;
    }

    WebPData final_data;
    if (WebPMuxAssemble(mux, &final_data) != WEBP_MUX_OK) {
        WebPMuxDelete(mux);
        WebPMemoryWriterClear(&writer);
        throw std::runtime_error("WebpProcessor: WebPMuxAssemble failed");
    }

    try {
        write_webp_data(output, final_data);
    } catch (...) {
        WebPMuxDelete(mux);
        WebPMemoryWriterClear(&writer);
        WebPDataClear(&final_data);
        throw;
    }

    WebPMuxDelete(mux);
    WebPMemoryWriterClear(&writer);
    WebPDataClear(&final_data);
}

struct AnimDecoderGuard {
    WebPAnimDecoder* dec = nullptr;
    ~AnimDecoderGuard() { if (dec) WebPAnimDecoderDelete(dec); }
};

struct AnimEncoderGuard {
    WebPAnimEncoder* enc = nullptr;
    ~AnimEncoderGuard() { if (enc) WebPAnimEncoderDelete(enc); }
};

void recompress_animated(const std::vector<uint8_t>& input_data,
                         const std::filesystem::path& output,
                         const ProcessingOptions& options) {
    WebPData webp_data{ .bytes=input_data.data(), .size=input_data.size() };

    // durations come from the container since WebPAnimDecoder only exposes cumulative timestamps
    std::vector<int> durations;
    {
        WebPDemuxer* demux = WebPDemux(&webp_data);
        if (!demux) throw std::runtime_error("WebpProcessor: WebPDemux failed");
        WebPIterator iter;
        if (WebPDemuxGetFrame(demux, 1, &iter)) {
            do {
                durations.push_back(iter.duration);
            } while (WebPDemuxNextFrame(&iter));
            WebPDemuxReleaseIterator(&iter);
        }
        WebPDemuxDelete(demux);
    }

    WebPAnimDecoderOptions dec_options;
    WebPAnimDecoderOptionsInit(&dec_options);
    dec_options.color_mode = MODE_RGBA;

    AnimDecoderGuard dec_guard{ WebPAnimDecoderNew(&webp_data, &dec_options) };
    if (!dec_guard.dec) throw std::runtime_error("WebpProcessor: WebPAnimDecoderNew failed");

    WebPAnimInfo anim_info;
    if (!WebPAnimDecoderGetInfo(dec_guard.dec, &anim_info)) {
        throw std::runtime_error("WebpProcessor: WebPAnimDecoderGetInfo failed");
    }

    WebPAnimEncoderOptions enc_options;
    WebPAnimEncoderOptionsInit(&enc_options);
    enc_options.anim_params.bgcolor = anim_info.bgcolor;
    enc_options.anim_params.loop_count = static_cast<int>(anim_info.loop_count);
    enc_options.minimize_size = 1; // let the encoder pick minimal per-frame regions/dispose/blend
    enc_options.allow_mixed = 0;   // keep every frame lossless

    AnimEncoderGuard enc_guard{ WebPAnimEncoderNew(static_cast<int>(anim_info.canvas_width),
                                                   static_cast<int>(anim_info.canvas_height),
                                                   &enc_options) };
    if (!enc_guard.enc) throw std::runtime_error("WebpProcessor: WebPAnimEncoderNew failed");

    WebPConfig config;
    if (!init_lossless_config(config)) {
        throw std::runtime_error("WebpProcessor: WebPConfig init failed");
    }

    int ts = 0;
    std::size_t frame_idx = 0;
    while (WebPAnimDecoderHasMoreFrames(dec_guard.dec)) {
        check_stop();
        uint8_t* buf = nullptr;
        int decoder_timestamp = 0;
        if (!WebPAnimDecoderGetNext(dec_guard.dec, &buf, &decoder_timestamp)) {
            throw std::runtime_error("WebpProcessor: WebPAnimDecoderGetNext failed");
        }
        if (frame_idx >= durations.size()) {
            throw std::runtime_error("WebpProcessor: frame count mismatch between demuxer and anim decoder");
        }

        WebPPicture picture;
        if (!WebPPictureInit(&picture)) {
            throw std::runtime_error("WebpProcessor: WebPPictureInit failed");
        }
        picture.width = static_cast<int>(anim_info.canvas_width);
        picture.height = static_cast<int>(anim_info.canvas_height);
        picture.use_argb = 1;
        if (!WebPPictureImportRGBA(&picture, buf, static_cast<int>(anim_info.canvas_width) * 4)) {
            WebPPictureFree(&picture);
            throw std::runtime_error("WebpProcessor: WebPPictureImportRGBA failed");
        }

        const bool added = WebPAnimEncoderAdd(enc_guard.enc, &picture, ts, &config);
        WebPPictureFree(&picture);
        if (!added) {
            check_stop();
            throw std::runtime_error(std::string("WebpProcessor: WebPAnimEncoderAdd failed: ") +
                                     WebPAnimEncoderGetError(enc_guard.enc));
        }

        ts += durations[frame_idx];
        ++frame_idx;
    }
    // final null-frame call closes out the last real frame's duration
    WebPAnimEncoderAdd(enc_guard.enc, nullptr, ts, nullptr);

    WebPData assembled{};
    if (!WebPAnimEncoderAssemble(enc_guard.enc, &assembled)) {
        throw std::runtime_error(std::string("WebpProcessor: WebPAnimEncoderAssemble failed: ") +
                                 WebPAnimEncoderGetError(enc_guard.enc));
    }

    WebPMux* mux = WebPMuxCreate(&assembled, 1);
    if (!mux) {
        WebPDataClear(&assembled);
        throw std::runtime_error("WebpProcessor: WebPMuxCreate failed");
    }

    try {
        copy_webp_metadata(mux, input_data, options.preserve_metadata);
    } catch (...) {
        WebPMuxDelete(mux);
        WebPDataClear(&assembled);
        throw;
    }

    WebPData final_data;
    if (WebPMuxAssemble(mux, &final_data) != WEBP_MUX_OK) {
        WebPMuxDelete(mux);
        WebPDataClear(&assembled);
        throw std::runtime_error("WebpProcessor: WebPMuxAssemble failed");
    }
    WebPDataClear(&assembled);

    try {
        write_webp_data(output, final_data);
    } catch (...) {
        WebPMuxDelete(mux);
        WebPDataClear(&final_data);
        throw;
    }

    WebPMuxDelete(mux);
    WebPDataClear(&final_data);
}

bool decode_webp_rgba8(const std::filesystem::path& path,
                       int& width,
                       int& height,
                       std::vector<uint8_t>& buffer) {
    std::vector<uint8_t> input_data;
    try {
        input_data = read_file_bytes(path);
    } catch (const std::exception&) {
        return false;
    }

    if (!WebPGetInfo(input_data.data(), input_data.size(), &width, &height)) {
        return false;
    }

    buffer.resize(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4);
    const uint8_t* result = WebPDecodeRGBAInto(input_data.data(),
                                         input_data.size(),
                                         buffer.data(),
                                         buffer.size(),
                                         width * 4);

    return result != nullptr;
}

// compares two animated webps by their fully-composited, decoded frame sequence
bool animated_frames_equal(const std::vector<uint8_t>& data_a, const std::vector<uint8_t>& data_b) {
    WebPData wa{ .bytes=data_a.data(), .size=data_a.size() };
    WebPData wb{ .bytes=data_b.data(), .size=data_b.size() };

    WebPAnimDecoderOptions opts;
    WebPAnimDecoderOptionsInit(&opts);
    opts.color_mode = MODE_RGBA;

    AnimDecoderGuard da{ WebPAnimDecoderNew(&wa, &opts) };
    AnimDecoderGuard db{ WebPAnimDecoderNew(&wb, &opts) };
    if (!da.dec || !db.dec) return false;

    WebPAnimInfo ia, ib;
    if (!WebPAnimDecoderGetInfo(da.dec, &ia) || !WebPAnimDecoderGetInfo(db.dec, &ib)) return false;

    if (ia.canvas_width != ib.canvas_width || ia.canvas_height != ib.canvas_height ||
        ia.loop_count != ib.loop_count || ia.frame_count != ib.frame_count) {
        return false;
    }

    const std::size_t frame_bytes = static_cast<std::size_t>(ia.canvas_width) * ia.canvas_height * 4;

    while (WebPAnimDecoderHasMoreFrames(da.dec)) {
        if (!WebPAnimDecoderHasMoreFrames(db.dec)) return false;

        uint8_t* buf_a = nullptr;
        uint8_t* buf_b = nullptr;
        int ts_a = 0, ts_b = 0;
        if (!WebPAnimDecoderGetNext(da.dec, &buf_a, &ts_a)) return false;
        if (!WebPAnimDecoderGetNext(db.dec, &buf_b, &ts_b)) return false;

        if (ts_a != ts_b) return false;
        if (std::memcmp(buf_a, buf_b, frame_bytes) != 0) return false;
    }
    return !WebPAnimDecoderHasMoreFrames(db.dec);
}

} // namespace

void WebpProcessor::recompress(const std::filesystem::path& input,
                               const std::filesystem::path& output, const ProcessingOptions &options) {
    Logger::log(LogLevel::Debug, "Entering recompress for " + input.string(), get_name());

    std::vector<uint8_t> input_data;
    try {
        input_data = read_file_bytes(input);
    } catch (const std::exception& e) {
        Logger::log(LogLevel::Error, e.what(), get_name());
        throw std::runtime_error("WebpProcessor: cannot read input file");
    }

    WebPBitstreamFeatures features;
    if (WebPGetFeatures(input_data.data(), input_data.size(), &features) != VP8_STATUS_OK) {
        Logger::log(LogLevel::Error, "Feature detection failed for: " + input.string(), get_name());
        throw std::runtime_error("WebpProcessor: feature detection failed");
    }

    const auto skip_copy = [&](const std::string& reason, const LogLevel level = LogLevel::Info) {
        Logger::log(level, reason, get_name());
        try {
            std::filesystem::copy_file(input, output, std::filesystem::copy_options::overwrite_existing);
        } catch (const std::exception& e) {
            Logger::log(LogLevel::Error, std::string("Failed to copy webp: ") + e.what(), get_name());
            throw std::runtime_error("Failed to copy skipped WebP");
        }
    };

    // a chunk running past the end of the file: the source's chunks can't be carried over
    const auto chunks_read = [&] { return source_chunks(input_data).has_value(); };
    const std::string malformed = "Malformed WebP container, leaving " + input.filename().string() + " unchanged";

    try {
        if (features.has_animation) {
            WebPData webp_data{ .bytes=input_data.data(), .size=input_data.size() };
            if (!all_frames_lossless(webp_data)) {
                skip_copy("Animated webp has one or more lossy frames, skipping recompression");
            } else if (!chunks_read()) {
                skip_copy(malformed, LogLevel::Warning);
            } else {
                recompress_animated(input_data, output, options);
            }
        } else if (features.format != 2) {
            skip_copy("Input is lossy webp, skipping recompression");
        } else if (!chunks_read()) {
            skip_copy(malformed, LogLevel::Warning);
        } else {
            recompress_static(input_data, output, options);
        }
    } catch (const std::exception& e) {
        Logger::log(LogLevel::Error, e.what(), get_name());
        throw;
    }

    Logger::log(LogLevel::Debug, "Exiting recompress for " + output.string(), get_name());
}

bool WebpProcessor::raw_equal(const std::filesystem::path& a,
                              const std::filesystem::path& b) const {
    std::vector<uint8_t> data_a, data_b;
    try {
        data_a = read_file_bytes(a);
        data_b = read_file_bytes(b);
    } catch (const std::exception& e) {
        Logger::log(LogLevel::Warning, e.what(), get_name());
        return false;
    }

    WebPBitstreamFeatures fa, fb;
    if (WebPGetFeatures(data_a.data(), data_a.size(), &fa) != VP8_STATUS_OK ||
        WebPGetFeatures(data_b.data(), data_b.size(), &fb) != VP8_STATUS_OK) {
        return false;
    }
    if (fa.has_animation != fb.has_animation) return false;

    if (fa.has_animation) {
        return animated_frames_equal(data_a, data_b);
    }

    int wa, ha, wb, hb;
    std::vector<uint8_t> img_a, img_b;
    const bool ok_a = decode_webp_rgba8(a, wa, ha, img_a);
    const bool ok_b = decode_webp_rgba8(b, wb, hb, img_b);
    if (!ok_a || !ok_b) return false;
    if (wa != wb || ha != hb) return false;
    return img_a == img_b;
}

bool WebpProcessor::is_signed(const std::filesystem::path& file_path) const {
    return c2pa::riff_has_manifest(file_path);
}

} // namespace chisel
