//
// Created by Giuseppe Francione on 19/10/25.
//

#include "../../include/ape_processor.hpp"
#include "../../include/logger.hpp"
#include "../../include/audio_metadata_util.hpp"
#include "../../include/file_utils.hpp"
#include "../../include/thread_pool.hpp"
#include <MACLib.h>
#include <APETag.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>


namespace {

/**
 * @brief RAII guard that provides a path to open with MACLib, guaranteeing a
 * recognized extension (.ape/.mac/.apl) as CreateIAPEDecompress requires one and
 * fails outright otherwise -- notably breaking on the executor's own pipeline temp
 * files, which are always suffixed ".tmp" regardless of the original format.
 */
class ApeExtensionGuard {
public:
    explicit ApeExtensionGuard(const std::filesystem::path& original) : path_(original) {
        std::string ext = original.extension().string();
        for (auto& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (ext == ".ape" || ext == ".mac" || ext == ".apl") return;

        const auto name = chisel::temp_name(original, "_link", ".ape");
        std::error_code ec;
        // a hard link in the temp folder, else next to the file (another volume), else a copy
        temp_link_ = std::filesystem::temp_directory_path() / name;
        std::filesystem::create_hard_link(original, temp_link_, ec);
        if (ec) {
            temp_link_ = original.parent_path() / name;
            std::filesystem::create_hard_link(original, temp_link_, ec);
        }
        if (ec) {
            temp_link_ = std::filesystem::temp_directory_path() / name;
            std::filesystem::copy_file(original, temp_link_, std::filesystem::copy_options::overwrite_existing, ec);
        }
        if (ec) {
            temp_link_.clear();
            throw std::runtime_error("ApeProcessor: failed to prepare a .ape-suffixed path for decoding");
        }
        path_ = temp_link_;
    }

    ~ApeExtensionGuard() {
        if (!temp_link_.empty()) {
            std::error_code ec;
            std::filesystem::remove(temp_link_, ec);
        }
    }

    ApeExtensionGuard(const ApeExtensionGuard&) = delete;
    ApeExtensionGuard& operator=(const ApeExtensionGuard&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
    std::filesystem::path temp_link_;
};

using Field = APE::IAPEDecompress;

// what the file was before it was compressed, and how its samples were stored there
constexpr int kContainerFlags = APE_FORMAT_FLAG_AIFF | APE_FORMAT_FLAG_W64 | APE_FORMAT_FLAG_SND |
                                APE_FORMAT_FLAG_CAF | APE_FORMAT_FLAG_BIG_ENDIAN | APE_FORMAT_FLAG_SIGNED_8_BIT;

// runs MACLib's frames on chisel's pool; those a stop leaves undone come back as an error
void frames_on_pool(void*, const int count, const APE::APE_PARALLEL_BODY body, void* data) {
    try {
        chisel::run_parallel(static_cast<std::size_t>(count),
                             [&](const std::size_t i) { body(data, static_cast<int>(i)); });
    } catch (const chisel::Interrupted&) {
    }
}

int frames_at_once(const int64_t blocks, const int64_t blocks_per_frame) {
    const chisel::ThreadPool* pool = chisel::ThreadPool::current();
    const auto threads = static_cast<int64_t>(pool ? std::min<std::size_t>(pool->size(), 32) : 1);
    return static_cast<int>(std::clamp<int64_t>((blocks + blocks_per_frame - 1) / blocks_per_frame, 1, threads));
}

struct ApeReader {
    explicit ApeReader(const std::filesystem::path& p) : name(p) {
        decoder.reset(CreateIAPEDecompress(name.path().wstring().c_str(), &error, true, true, false));
        if (error != ERROR_SUCCESS) decoder.reset();
        if (!decoder) return;
        blocks = info(Field::APE_INFO_TOTAL_BLOCKS);
        block_align = info(Field::APE_INFO_BLOCK_ALIGN);
        flags = static_cast<int>(info(Field::APE_INFO_FORMAT_FLAGS));
        const int64_t frame = info(Field::APE_INFO_BLOCKS_PER_FRAME);
        if (blocks <= 0 || block_align <= 0 || frame <= 0) return;
        decoder->SetNumberOfThreads(frames_at_once(blocks, frame));
        decoder->SetParallelFor(frames_on_pool, nullptr);
        find_tags(p);
    }

    [[nodiscard]] int64_t info(const Field::APE_DECOMPRESS_FIELDS field) const { return decoder->GetInfo(field); }

    // the original file's bytes before and after its audio
    [[nodiscard]] std::vector<uint8_t> header() const {
        if (flags & APE_FORMAT_FLAG_CREATE_WAV_HEADER) return {};
        std::vector<uint8_t> bytes(static_cast<std::size_t>(std::max<int64_t>(info(Field::APE_INFO_WAV_HEADER_BYTES), 0)));
        if (!bytes.empty() && decoder->GetInfo(Field::APE_INFO_WAV_HEADER_DATA, reinterpret_cast<APE::int64>(bytes.data()),
                                               static_cast<APE::int64>(bytes.size())) != ERROR_SUCCESS)
            throw std::runtime_error("can't read the original header");
        return bytes;
    }
    [[nodiscard]] std::vector<uint8_t> trailer() const { return file_bytes(tags_at - trailer_size, trailer_size); }
    [[nodiscard]] std::vector<uint8_t> tags() const { return file_bytes(tags_at, file_size - tags_at); }

    // the blocks read, 0 at the end, -1 if they can't be decoded
    int64_t read(std::vector<uint8_t>& buffer) const {
        APE::int64 got = 0;
        const int rc = decoder->GetData(buffer.data(), static_cast<int64_t>(buffer.size()) / block_align, &got);
        chisel::check_stop();
        return rc == ERROR_SUCCESS ? got : -1;
    }

    ApeExtensionGuard name;
    std::unique_ptr<APE::IAPEDecompress> decoder;
    int error = ERROR_SUCCESS;
    int64_t blocks = 0;
    int64_t block_align = 0;
    int flags = 0;
    std::vector<uint8_t> id3;   // ID3v2 tags in front of the file
    int64_t file_size = 0;
    int64_t trailer_size = 0;
    int64_t tags_at = -1;       // where the tags at the end start, -1 if the file doesn't add up

private:
    [[nodiscard]] std::vector<uint8_t> file_bytes(const int64_t at, const int64_t size) const {
        std::vector<uint8_t> bytes(static_cast<std::size_t>(size));
        std::ifstream file(name.path(), std::ios::binary);
        if (size > 0 && (!file.seekg(at) || !file.read(reinterpret_cast<char*>(bytes.data()), size)))
            throw std::runtime_error("can't read the end of the file");
        return bytes;
    }

    void find_tags(const std::filesystem::path& p) {
        id3 = chisel::AudioMetadataUtil::foreignId3v2Tags(p);
        file_size = static_cast<int64_t>(std::filesystem::file_size(p));
        trailer_size = info(Field::APE_INFO_WAV_TERMINATING_BYTES);
        std::ifstream file(p, std::ios::binary);
        APE::APE_DESCRIPTOR descriptor{};
        file.seekg(static_cast<std::streamoff>(id3.size()));
        file.read(reinterpret_cast<char*>(&descriptor), sizeof descriptor);
        if (!file || (std::memcmp(descriptor.cID, "MAC ", 4) != 0 && std::memcmp(descriptor.cID, "MACF", 4) != 0)) return;

        auto* tag = reinterpret_cast<APE::IAPETag*>(info(Field::APE_INFO_TAG));
        const int64_t tag_size = tag ? tag->GetTagBytes() : 0;
        int64_t end = file_size - tag_size;
        if (info(Field::APE_INFO_FILE_VERSION) >= 3980) {
            const auto* raw = reinterpret_cast<const uint8_t*>(&descriptor);
            const auto field = [raw](const std::size_t offset) { return static_cast<int64_t>(chisel::read_le32(raw + offset)); };
            const int64_t frames = field(offsetof(APE::APE_DESCRIPTOR, nAPEFrameDataBytes)) +
                                   (field(offsetof(APE::APE_DESCRIPTOR, nAPEFrameDataBytesHigh)) << 32);
            trailer_size = field(offsetof(APE::APE_DESCRIPTOR, nTerminatingDataBytes));
            end = info(Field::APE_INFO_SEEK_BYTE) + frames + trailer_size;
        }
        const bool header_fits = flags & APE_FORMAT_FLAG_CREATE_WAV_HEADER || info(Field::APE_INFO_WAV_HEADER_BYTES) <= file_size;
        if (header_fits && end >= trailer_size && end <= file_size - tag_size) tags_at = end;
    }
};

// MACLib only makes integer WAV headers, so float samples need one of ours; none past what a WAV can hold
std::vector<uint8_t> float_wav_header(const APE::WAVEFORMATEX& format, const int64_t bytes) {
    if (bytes > std::numeric_limits<uint32_t>::max() - 36) return {};
    std::vector<uint8_t> h(44);
    std::memcpy(h.data(), "RIFF", 4);
    chisel::write_le32(h.data() + 4, static_cast<uint32_t>(bytes + 36));
    std::memcpy(h.data() + 8, "WAVEfmt ", 8);
    chisel::write_le32(h.data() + 16, 16);
    chisel::write_le16(h.data() + 20, 3);
    chisel::write_le16(h.data() + 22, format.nChannels);
    chisel::write_le32(h.data() + 24, format.nSamplesPerSec);
    chisel::write_le32(h.data() + 28, format.nAvgBytesPerSec);
    chisel::write_le16(h.data() + 32, format.nBlockAlign);
    chisel::write_le16(h.data() + 34, format.wBitsPerSample);
    std::memcpy(h.data() + 36, "data", 4);
    chisel::write_le32(h.data() + 40, static_cast<uint32_t>(bytes));
    return h;
}

APE::WAVEFORMATEX wave_format(const ApeReader& in) {
    APE::WAVEFORMATEX format{};
    in.decoder->GetInfo(Field::APE_INFO_WAVEFORMATEX, reinterpret_cast<APE::int64>(&format));
    return format;
}

constexpr int64_t kReadBlocks = 73728;

} // namespace

namespace chisel {

void ApeProcessor::recompress(const std::filesystem::path& input,
                              const std::filesystem::path& output, const ProcessingOptions &options) {
    Logger::log(LogLevel::Debug, "Entering recompress for " + input.string(), get_name());

    const auto leave_as_is = [&](const LogLevel level, const std::string& why) {
        Logger::log(level, why + ", left as is: " + input.string(), get_name());
        std::filesystem::copy_file(input, output, std::filesystem::copy_options::overwrite_existing);
    };

    const auto unsupported = [](const int rc) {
        return (rc >= ERROR_INPUT_FILE_TOO_LARGE && rc <= ERROR_INPUT_FILE_UNSUPPORTED_CHANNEL_COUNT) ||
               rc == ERROR_UNSUPPORTED_FILE_TYPE || rc == ERROR_UNSUPPORTED_FILE_VERSION;
    };

    const ApeReader in(input);
    if (!in.decoder) {
        const std::string reason = " (MACLib error " + std::to_string(in.error) + ")";
        // a header MACLib can't read is a damaged file, left as it is
        if (in.error == ERROR_IO_READ || in.error == ERROR_INVALID_INPUT_FILE || in.error == ERROR_INPUT_FILE_TOO_SMALL)
            return leave_as_is(LogLevel::Warning, "Damaged APE" + reason);
        if (unsupported(in.error)) return leave_as_is(LogLevel::Info, "APE that MACLib doesn't support" + reason);
        throw std::runtime_error("ApeProcessor: cannot create APE decompress (err: " + std::to_string(in.error) + ")");
    }
    if (in.info(Field::APE_INFO_APL)) return leave_as_is(LogLevel::Info, "Link to a part of another APE");
    if (in.blocks <= 0 || in.block_align <= 0) return leave_as_is(LogLevel::Info, "APE with no audio");
    if (in.tags_at < 0) return leave_as_is(LogLevel::Warning, "Damaged APE (parts missing or in unexpected places)");

    const APE::WAVEFORMATEX format = wave_format(in);
    const bool is_float = in.flags & APE_FORMAT_FLAG_FLOATING_POINT;
    if (is_float && format.wBitsPerSample != 32) return leave_as_is(LogLevel::Warning, "Damaged APE (float samples of another size)");

    // with no header to keep, decompressing makes a WAV one
    std::vector<uint8_t> header, trailer;
    int flags = in.flags & APE_FORMAT_FLAG_FLOATING_POINT;
    if (options.preserve_metadata) header = in.header();
    if (!header.empty()) {
        trailer = in.trailer();
        flags |= in.flags & kContainerFlags;
    } else if (is_float) {
        header = float_wav_header(format, in.blocks * in.block_align);
        if (header.empty()) return leave_as_is(LogLevel::Info, "Float APE too long for a new WAV header");
    }

    // the highest level isn't always the smallest, above all on short files
    struct Attempt {
        int level;
        std::filesystem::path path;
        std::unique_ptr<APE::IAPECompress> encoder;
    };
    std::vector<Attempt> attempts;
    struct Cleanup {
        std::vector<Attempt>& attempts;
        const std::filesystem::path& output;
        ~Cleanup() {
            for (Attempt& a : attempts) {
                a.encoder.reset();
                std::error_code ec;
                if (a.path != output) std::filesystem::remove(a.path, ec);
            }
        }
    } cleanup{attempts, output};

    const bool current = in.info(Field::APE_INFO_FILE_VERSION) == APE_FILE_VERSION_NUMBER;
    for (const auto& [level, blocks_per_frame] : {std::pair{APE_COMPRESSION_LEVEL_INSANE, int64_t{73728} * 16},
                                                  std::pair{APE_COMPRESSION_LEVEL_EXTRA_HIGH, int64_t{73728} * 4}}) {
        // the same level gives back the same frames
        if (options.preserve_metadata && current && in.info(Field::APE_INFO_COMPRESSION_LEVEL) == level) continue;
        Attempt& a = attempts.emplace_back();
        a.level = level;
        a.path = output;
        if (attempts.size() > 1) a.path += ".alt";
        std::error_code ec;
        std::filesystem::remove(a.path, ec);
        a.encoder.reset(CreateIAPECompress());
        if (!a.encoder) throw std::runtime_error("ApeProcessor: cannot create APE encoder");
        a.encoder->SetNumberOfThreads(frames_at_once(in.blocks, blocks_per_frame));
        a.encoder->SetParallelFor(frames_on_pool, nullptr);
        const int rc = a.encoder->Start(a.path.wstring().c_str(), &format, is_float, in.blocks * in.block_align, level,
                                        header.empty() ? nullptr : header.data(),
                                        header.empty() ? CREATE_WAV_HEADER_ON_DECOMPRESSION
                                                       : static_cast<APE::int64>(header.size()),
                                        flags);
        if (unsupported(rc)) {
            a.encoder.reset();
            return leave_as_is(LogLevel::Info, "APE that MACLib can't encode (error " + std::to_string(rc) + ")");
        }
        if (rc != ERROR_SUCCESS)
            throw std::runtime_error("ApeProcessor: encoder start failed (err: " + std::to_string(rc) + ")");
    }

    std::vector<uint8_t> buffer(static_cast<std::size_t>(kReadBlocks * in.block_align));
    int64_t done = 0;
    while (done < in.blocks) {
        const int64_t got = in.read(buffer);
        if (got <= 0) {
            for (Attempt& a : attempts) a.encoder.reset();
            return leave_as_is(LogLevel::Warning, "Damaged APE (frames that don't decode)");
        }
        for (const Attempt& a : attempts) {
            const auto rc = a.encoder->AddData(buffer.data(), got * in.block_align);
            check_stop();
            if (rc != ERROR_SUCCESS) throw std::runtime_error("ApeProcessor: AddData failed");
        }
        done += got;
    }

    const Attempt* best = nullptr;
    std::uintmax_t best_size = 0;
    for (Attempt& a : attempts) {
        const auto trailing = static_cast<APE::int64>(trailer.size());
        const int rc = a.encoder->Finish(trailer.empty() ? nullptr : trailer.data(), trailing, trailing);
        check_stop();
        a.encoder.reset();
        if (rc != ERROR_SUCCESS) throw std::runtime_error("ApeProcessor: Finish failed");
        const std::uintmax_t size = std::filesystem::file_size(a.path);
        Logger::log(LogLevel::Debug, "level " + std::to_string(a.level) + ": " + std::to_string(size) + " bytes", get_name());
        if (!best || size < best_size) {
            best = &a;
            best_size = size;
        }
    }
    if (best->path != output) {
        std::filesystem::remove(output);
        std::filesystem::rename(best->path, output);
    }

    if (options.preserve_metadata) {
        // the tags at the end go over byte by byte, those in front too, which MAC reads past but doesn't write
        if (const std::vector<uint8_t> tags = in.tags(); !tags.empty()) {
            std::ofstream out(output, std::ios::binary | std::ios::app);
            out.write(reinterpret_cast<const char*>(tags.data()), static_cast<std::streamsize>(tags.size()));
            out.close();
            if (!out) throw std::runtime_error("ApeProcessor: can't write the tags");
        }
        if (!in.id3.empty()) AudioMetadataUtil::writeWithHead(output, output, in.id3, 0);
    }

    Logger::log(LogLevel::Debug, "Exiting recompress for " + output.string(), get_name());
}

std::optional<ExtractedContent> ApeProcessor::prepare_extraction(const std::filesystem::path& input_path) {
    return AudioMetadataUtil::prepareCoverExtraction(input_path, "ape-processor", get_name());
}

std::filesystem::path ApeProcessor::finalize_extraction(const ExtractedContent &content, const ProcessingOptions &) {
    return AudioMetadataUtil::finalizeCoverExtraction(content, get_name());
}

bool ApeProcessor::raw_equal(const std::filesystem::path& a,
                             const std::filesystem::path& b) const {
    try {
        const ApeReader ra(a), rb(b);
        if (!ra.decoder || !rb.decoder || ra.tags_at < 0 || rb.tags_at < 0 || ra.blocks != rb.blocks || ra.block_align != rb.block_align ||
            (ra.flags ^ rb.flags) & APE_FORMAT_FLAG_FLOATING_POINT)
            return false;
        for (const auto field : {Field::APE_INFO_SAMPLE_RATE, Field::APE_INFO_CHANNELS, Field::APE_INFO_BITS_PER_SAMPLE})
            if (ra.info(field) != rb.info(field)) return false;

        // the original file's header and trailer may be left out, never changed
        if (!(rb.flags & APE_FORMAT_FLAG_CREATE_WAV_HEADER)) {
            const bool kept = !((ra.flags ^ rb.flags) & kContainerFlags) && ra.header() == rb.header() &&
                              ra.trailer() == rb.trailer();
            if (!kept && (!(rb.flags & APE_FORMAT_FLAG_FLOATING_POINT) || rb.flags & kContainerFlags || rb.trailer_size != 0 ||
                          rb.header() != float_wav_header(wave_format(rb), rb.blocks * rb.block_align)))
                return false;
        }

        std::vector<uint8_t> pa(static_cast<std::size_t>(kReadBlocks * ra.block_align)), pb(pa.size());
        for (int64_t left = ra.blocks; left > 0;) {
            const int64_t got = ra.read(pa);
            if (got <= 0 || rb.read(pb) != got ||
                !std::equal(pa.begin(), pa.begin() + static_cast<std::ptrdiff_t>(got * ra.block_align), pb.begin()))
                return false;
            left -= got;
        }
        return true;
    } catch (const Interrupted&) {
        throw;
    } catch (const std::exception& e) {
        Logger::log(LogLevel::Error, std::string("raw_equal failed: ") + e.what(), get_name());
        return false;
    }
}

} // namespace chisel
