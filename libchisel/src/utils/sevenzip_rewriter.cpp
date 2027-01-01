//
// Created by Giuseppe Francione on 01/01/27.
//

#include "../../include/sevenzip_rewriter.hpp"
#include "sevenzip_format.hpp"
#include "bcj2_encoder.hpp"
#include "lzma_search.hpp"
#include "ppmd7_encoder.h"
#include "../../include/archive_manifest.hpp"
#include "../../include/file_utils.hpp"
#include "../../include/logger.hpp"
#include "../../include/thread_pool.hpp"
#include <archive.h>
#include <archive_entry.h>
#include <libdeflate.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <numeric>
#include <span>
#include <stdexcept>
#include <utility>

namespace chisel {

namespace fs = std::filesystem;

namespace sevenzip {

static constexpr std::size_t kPiece = 1 << 20;
static constexpr bool kSmallAddressSpace = sizeof(void*) < 8;
// unpacking takes as much memory as the dictionary: a larger one than 7-Zip's best level only if the source had it
static constexpr std::uint64_t kDictionary = 64ull << 20;
static constexpr std::uint64_t kLargestDictionary = (kSmallAddressSpace ? 64ull : 256ull) << 20;
static constexpr std::uint64_t kPpmdMemory = 192ull << 20;
static constexpr std::uint64_t kUnknown = std::numeric_limits<std::uint64_t>::max();

// --- reading ---

using Take = std::function<bool(const std::uint8_t*, std::size_t)>;

/**
 * @brief Goes through a 7z with libarchive, which gives the files in the order of the header.
 * @param each Called for each file with content; returns what takes its bytes, or an empty function to stop there.
 * @return Empty, or what went wrong.
 */
static std::string each_stream(const fs::path& path, const Header& header, const std::function<Take(std::size_t)>& each,
                               const std::function<bool(std::size_t)>& end) {
    const std::unique_ptr<archive, decltype(&archive_read_free)> a(archive_read_new(), archive_read_free);
    if (!a) return "no reader";
    archive_read_support_format_7zip(a.get());
#ifdef _WIN32
    int status = archive_read_open_filename_w(a.get(), path.wstring().c_str(), kPiece);
#else
    int status = archive_read_open_filename(a.get(), path.string().c_str(), kPiece);
#endif
    if (status != ARCHIVE_OK) return archive_error(a.get());
    std::size_t stream = 0;
    archive_entry* entry = nullptr;
    for (const FileInfo& file : header.files) {
        check_stop();
        // a warning is about a name this locale can't hold: names come from the header
        status = archive_read_next_header(a.get(), &entry);
        if (status == ARCHIVE_EOF) return "libarchive finds fewer files";
        if (status < ARCHIVE_WARN) return archive_error(a.get());
        if (!file.has_stream) continue;
        const Take take = each(stream);
        if (!take) return "can't create a file";
        // the reader has already used up a link's content
        if (archive_entry_filetype(entry) == AE_IFLNK) {
            const char* const target = archive_entry_symlink_utf8(entry);
            if (target == nullptr || !take(reinterpret_cast<const std::uint8_t*>(target), std::strlen(target))) return "a link can't be read";
        }
        const void* data = nullptr;
        std::size_t size = 0;
        la_int64_t offset = 0;
        while ((status = archive_read_data_block(a.get(), &data, &size, &offset)) == ARCHIVE_OK) {
            check_stop();
            if (!take(static_cast<const std::uint8_t*>(data), size)) return "the content of " + file.name + " differs or can't be written";
        }
        if (status != ARCHIVE_EOF) return archive_error(a.get());
        if (!end(stream)) return "the content of " + file.name + " doesn't match its size or checksum";
        ++stream;
    }
    return archive_read_next_header(a.get(), &entry) == ARCHIVE_EOF ? "" : "libarchive finds more files";
}

static bool is_plain_file(const FileInfo& file) {
    constexpr std::uint32_t kDirectory = 0x10, kReparsePoint = 0x400, kUnixMode = 0x8000;
    if (file.attributes & (kDirectory | kReparsePoint)) return false;
    return (file.attributes & kUnixMode) == 0 || (file.attributes >> 28) == 8;
}

// --- planning ---

// the files as they are now
struct Content {
    fs::path path;
    std::uint64_t size = 0;
    std::uint32_t crc = 0;
    enum class Kind : std::uint8_t { Other, Code, Text } kind = Kind::Other;
    std::uint64_t dense = 0; ///< bytes of the pieces that look compressed already
};

/**
 * @brief Files one after the other, as a block holds them.
 */
class Joined {
public:
    explicit Joined(const std::span<const Content> files) : files_(files) {
        for (const Content& f : files) ends_.push_back((ends_.empty() ? 0 : ends_.back()) + f.size);
    }
    [[nodiscard]] std::uint64_t size() const { return ends_.back(); }
    [[nodiscard]] const std::vector<std::uint64_t>& ends() const { return ends_; }

    /// @brief Reads the next bytes, as many as fit unless the end comes first.
    std::size_t read(const std::span<std::uint8_t> out) {
        std::size_t done = 0;
        while (done < out.size() && at_ < size()) {
            if (at_ == ends_[file_] || !in_.is_open()) {
                while (at_ >= ends_[file_]) ++file_;
                open();
            }
            const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(out.size() - done, ends_[file_] - at_));
            if (!in_.read(reinterpret_cast<char*>(out.data() + done), static_cast<std::streamsize>(n))) {
                throw std::runtime_error("can't read " + files_[file_].path.string());
            }
            done += n;
            at_ += n;
        }
        return done;
    }
    void seek(const std::uint64_t at) {
        at_ = at;
        file_ = 0;
        in_.close();
    }

private:
    void open() {
        in_.close();
        in_.clear();
        in_.open(files_[file_].path, std::ios::binary);
        in_.seekg(static_cast<std::streamoff>(at_ - (file_ == 0 ? 0 : ends_[file_ - 1])));
    }

    std::span<const Content> files_;
    std::vector<std::uint64_t> ends_;
    std::uint64_t at_ = 0;
    std::size_t file_ = 0;
    std::ifstream in_;
};

struct Method {
    enum class Kind : std::uint8_t { Lzma, Bcj2, Ppmd } kind = Kind::Lzma;
    lzma_vli lzma = LZMA_FILTER_LZMA2;
    std::vector<lzma_filter> front{};
    Model model{};
    unsigned order = 0;
};

// a block as it would be written, from files that are done or from the source
struct Packed {
    Block block;
    std::vector<fs::path> parts; ///< one for each packed stream; none for a block to copy from the source
    std::uint64_t total = kUnknown;
};

// what a block takes in the file, its part of the header more or less
static std::uint64_t cost_of(const Packed& packed) {
    if (packed.total == kUnknown) return kUnknown;
    std::uint64_t cost = packed.total + 2;
    for (const Coder& coder : packed.block.coders) cost += 4 + coder.method.size() + coder.properties.size();
    return cost;
}

// files next to each other that may share a block, and the smallest block found for them
struct Range {
    std::size_t first = 0;
    std::size_t last = 0;
    std::uint64_t size = 0;
    std::vector<Method> methods;
    std::atomic<std::uint64_t> smallest{kUnknown};
    std::mutex mutex;
    Packed best;
    std::size_t best_method = 0;
};

static std::uint32_t dictionary_for(const std::uint64_t size, const std::uint64_t largest) {
    return static_cast<std::uint32_t>(std::clamp<std::uint64_t>(size, LZMA_DICT_SIZE_MIN, largest));
}

static const Bytes& method_of(const lzma_vli filter) {
    static const std::map<lzma_vli, Bytes> kMethods = {
        {LZMA_FILTER_X86, kX86},       {LZMA_FILTER_ARM, kArm},     {LZMA_FILTER_ARMTHUMB, kArmThumb}, {LZMA_FILTER_POWERPC, kPowerPc},
        {LZMA_FILTER_IA64, kIa64},     {LZMA_FILTER_SPARC, kSparc}, {LZMA_FILTER_ARM64, kArm64},       {LZMA_FILTER_DELTA, kDelta},
        {LZMA_FILTER_LZMA2, kLzma2},   {LZMA_FILTER_LZMA1EXT, kLzma}};
    return kMethods.at(filter);
}

static Coder coder_of(const lzma_filter& filter) {
    Coder coder{.method=method_of(filter.id)};
    uint32_t size = 0;
    if (lzma_properties_size(&size, &filter) != LZMA_OK) throw std::runtime_error("lzma filter without properties");
    coder.properties.resize(size);
    if (size > 0 && lzma_properties_encode(&filter, coder.properties.data()) != LZMA_OK) throw std::runtime_error("lzma filter without properties");
    return coder;
}

/**
 * @brief A packed stream on its way to disk, given up as soon as its block can't be the smallest any more.
 */
class PackFile {
public:
    PackFile(fs::path path, const Range& range, const std::uint64_t others) : path_(std::move(path)), range_(range), others_(others) {
        out_.open(path_, std::ios::binary | std::ios::trunc);
        if (!out_) throw std::runtime_error("can't create " + path_.string());
    }
    PackFile(const PackFile&) = delete;
    PackFile& operator=(const PackFile&) = delete;
    ~PackFile() {
        if (kept_) return;
        std::error_code ec;
        out_.close();
        fs::remove(path_, ec);
    }
    bool put(const std::uint8_t* data, const std::size_t n) {
        out_.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(n));
        if (!out_) throw std::runtime_error("can't write " + path_.string());
        size_ += n;
        return size_ + others_ <= range_.smallest;
    }
    fs::path keep() {
        out_.close();
        if (!out_) throw std::runtime_error("can't write " + path_.string());
        kept_ = true;
        return path_;
    }
    [[nodiscard]] std::uint64_t size() const { return size_; }

private:
    fs::path path_;
    const Range& range_;
    std::uint64_t others_;
    std::ofstream out_;
    std::uint64_t size_ = 0;
    bool kept_ = false;
};

// false when the output got too large or there is no memory for the encoder
static bool encode(const std::span<const lzma_filter> chain, const std::function<std::size_t(std::span<std::uint8_t>)>& read, PackFile& out) {
    struct Encoder {
        lzma_stream stream = LZMA_STREAM_INIT;
        ~Encoder() { lzma_end(&stream); }
    } encoder;
    lzma_stream& s = encoder.stream;
    lzma_ret ret = lzma_raw_encoder(&s, chain.data());
    if (ret == LZMA_MEM_ERROR) return false;
    if (ret != LZMA_OK) throw std::runtime_error("failed to init lzma encoder: " + std::to_string(ret));
    Bytes input(kPiece), output(1 << 16);
    lzma_action action = LZMA_RUN;
    do {
        check_stop();
        if (s.avail_in == 0 && action == LZMA_RUN) {
            s.next_in = input.data();
            s.avail_in = read(input);
            if (s.avail_in < input.size()) action = LZMA_FINISH;
        }
        s.next_out = output.data();
        s.avail_out = output.size();
        ret = lzma_code(&s, action);
        if (ret == LZMA_MEM_ERROR) return false;
        if (ret != LZMA_OK && ret != LZMA_STREAM_END) throw std::runtime_error("lzma compression failed: " + std::to_string(ret));
        if (!out.put(output.data(), output.size() - s.avail_out)) return false;
    } while (ret != LZMA_STREAM_END);
    return true;
}

static std::vector<lzma_filter> chain_of(const std::vector<lzma_filter>& front, const lzma_filter& last) {
    std::vector<lzma_filter> chain(front);
    chain.push_back(last);
    chain.push_back({.id=LZMA_VLI_UNKNOWN, .options=nullptr});
    return chain;
}

static lzma_options_lzma options_for(const Model& model, const std::uint64_t size, const std::uint64_t largest_dictionary) {
    lzma_options_lzma options{};
    if (lzma_lzma_preset(&options, 9 | LZMA_PRESET_EXTREME)) throw std::runtime_error("unsupported lzma preset");
    set_model(options, model);
    options.dict_size = dictionary_for(size, largest_dictionary);
    lzma_set_ext_size(options, size);
    return options;
}

// packs a range with one method; nothing when another one is already smaller
class Packer {
public:
    Packer(const std::span<const Content> files, const fs::path& work_dir, const std::uint64_t dictionary)
        : files_(files), work_dir_(work_dir), dictionary_(dictionary) {}

    void pack(Range& range, const std::size_t index) {
        const Method& method = range.methods[index];
        Packed packed;
        switch (method.kind) {
            case Method::Kind::Lzma: packed = lzma(range, method); break;
            case Method::Kind::Bcj2: packed = bcj2(range, method.lzma); break;
            case Method::Kind::Ppmd: packed = ppmd(range, method.order); break;
        }
        if (packed.total == kUnknown) return;
        packed.block.files = range.last - range.first;
        const std::lock_guard lock(range.mutex);
        if (std::pair(cost_of(packed), index) < std::pair(cost_of(range.best), range.best_method)) {
            std::swap(range.best, packed);
            range.best_method = index;
            range.smallest = cost_of(range.best);
        }
        std::error_code ec;
        for (const auto& part : packed.parts) fs::remove(part, ec);
    }

    [[nodiscard]] std::uint64_t memory(const Range& range, const Method& method) const {
        if (method.kind == Method::Kind::Ppmd) return ppmd_memory(range.size);
        lzma_options_lzma options = options_for(method.model, range.size, dictionary_);
        return lzma_raw_encoder_memusage(chain_of(method.front, {.id=method.lzma, .options=&options}).data());
    }

private:
    [[nodiscard]] std::span<const Content> files_of(const Range& range) const { return files_.subspan(range.first, range.last - range.first); }
    fs::path part() { return work_dir_ / (".chisel-pack-" + std::to_string(next_++)); }

    Packed lzma(const Range& range, const Method& method) {
        lzma_options_lzma options = options_for(method.model, range.size, dictionary_);
        const auto chain = chain_of(method.front, {.id=method.lzma, .options=&options});
        Joined in(files_of(range));
        PackFile out(part(), range, 0);
        if (!encode(chain, [&in](const std::span<std::uint8_t> data) { return in.read(data); }, out)) return {};
        Packed packed;
        Block& b = packed.block;
        b.coders.push_back(coder_of(chain[method.front.size()]));
        for (const lzma_filter& filter : method.front) {
            b.bindings.emplace_back(b.coders.size(), b.coders.size() - 1);
            b.coders.push_back(coder_of(filter));
        }
        b.sizes.assign(b.coders.size(), range.size);
        b.packed = {0};
        b.pack_sizes = {out.size()};
        packed.total = out.size();
        packed.parts.push_back(out.keep());
        return packed;
    }

    Packed bcj2(const Range& range, const lzma_vli lzma) {
        Joined in(files_of(range));
        Bcj2Encoder split(in.ends());
        const std::vector<Content> main_file{{.path=part()}};
        const struct Remove {
            const fs::path& path;
            ~Remove() {
                std::error_code ec;
                fs::remove(path, ec);
            }
        } remove{main_file[0].path};
        std::uint64_t main_size = 0;
        {
            std::ofstream out(main_file[0].path, std::ios::binary | std::ios::trunc);
            Bytes input(kPiece), main;
            for (bool last = false; !last;) {
                check_stop();
                const std::size_t n = in.read(input);
                last = n < input.size();
                main.clear();
                split.add(std::span(input).first(n), main);
                if (last) split.finish(main);
                out.write(reinterpret_cast<const char*>(main.data()), static_cast<std::streamsize>(main.size()));
                main_size += main.size();
            }
            out.close();
            if (!out) throw std::runtime_error("can't write " + main_file[0].path.string());
        }
        if (split.calls.empty() || split.jumps.empty()) return {};

        // the targets come first because they are soon done
        Packed packed;
        Block& b = packed.block;
        std::vector<std::unique_ptr<PackFile>> files;
        std::uint64_t others = split.choices.size();
        for (const Bytes* const targets : {&split.jumps, &split.calls}) {
            const Trials trials(*targets);
            lzma_options_lzma options = options_for(trials.best_model({}), targets->size(), dictionary_);
            const auto chain = chain_of({}, {.id=LZMA_FILTER_LZMA1EXT, .options=&options});
            files.push_back(std::make_unique<PackFile>(part(), range, others));
            std::size_t at = 0;
            const auto read = [&](const std::span<std::uint8_t> data) {
                const std::size_t n = std::min(data.size(), targets->size() - at);
                std::copy_n(targets->begin() + static_cast<std::ptrdiff_t>(at), n, data.begin());
                at += n;
                return n;
            };
            if (!encode(chain, read, *files.back())) return {};
            others += files.back()->size();
            b.coders.push_back(coder_of(chain[0]));
            b.sizes.push_back(targets->size());
        }
        std::vector<Content> sized = main_file;
        sized[0].size = main_size;
        Joined main(sized);
        const Trials trials(main_size, [&main](const std::uint64_t at, const std::span<std::uint8_t> out) {
            main.seek(at);
            main.read(out);
        });
        lzma_options_lzma options = options_for(trials.best_model({}), main_size, dictionary_);
        const auto chain = chain_of({}, {.id=lzma, .options=&options});
        files.push_back(std::make_unique<PackFile>(part(), range, others));
        main.seek(0);
        if (!encode(chain, [&main](const std::span<std::uint8_t> data) { return main.read(data); }, *files.back())) return {};
        files.push_back(std::make_unique<PackFile>(part(), range, 0));
        files.back()->put(split.choices.data(), split.choices.size());

        // coders and streams in the order 7-Zip writes them, the only one that libarchive reads
        b.coders.push_back(coder_of(chain[0]));
        b.coders.push_back({.method=kBcj2, .properties={}, .inputs=4, .outputs=1});
        b.sizes.push_back(main_size);
        b.sizes.push_back(range.size);
        b.bindings = {{5, 0}, {4, 1}, {3, 2}};
        b.packed = {2, 6, 1, 0};
        for (const std::size_t i : {2u, 3u, 1u, 0u}) {
            b.pack_sizes.push_back(files[i]->size());
            packed.parts.push_back(files[i]->keep());
        }
        packed.total = b.pack_size();
        return packed;
    }

    static std::uint32_t ppmd_memory(const std::uint64_t size) {
        std::uint64_t memory = 1 << 20;
        while (memory < size * 16 && memory < kPpmdMemory) memory <<= 1;
        return static_cast<std::uint32_t>(std::min(memory, kPpmdMemory));
    }

    Packed ppmd(const Range& range, const unsigned order) {
        struct State {
            Joined in;
            PackFile out;
            std::exception_ptr error; ///< nothing may be thrown through the C encoder
        } state{.in=Joined(files_of(range)), .out=PackFile(part(), range, 0), .error=nullptr};
        const std::uint32_t memory = ppmd_memory(range.size);
        const int result = chisel_ppmd7_encode(
            order, memory,
            [](void* user, unsigned char* data, const std::size_t size) -> long {
                auto& s = *static_cast<State*>(user);
                try {
                    check_stop();
                    return static_cast<long>(s.in.read({data, size}));
                } catch (...) {
                    s.error = std::current_exception();
                    return 0;
                }
            },
            [](void* user, const unsigned char* data, const std::size_t size) -> int {
                auto& s = *static_cast<State*>(user);
                try {
                    return s.out.put(data, size) ? 1 : 0;
                } catch (...) {
                    s.error = std::current_exception();
                    return 0;
                }
            },
            &state);
        if (state.error) std::rethrow_exception(state.error);
        if (result != CHISEL_PPMD7_OK) return {};
        Packed packed;
        Block& b = packed.block;
        b.coders.push_back({.method=kPpmd, .properties=Bytes(5)});
        b.coders[0].properties[0] = static_cast<std::uint8_t>(order);
        write_le32(&b.coders[0].properties[1], memory);
        b.sizes = {range.size};
        b.packed = {0};
        b.pack_sizes = {state.out.size()};
        packed.total = state.out.size();
        packed.parts.push_back(state.out.keep());
        return packed;
    }

    std::span<const Content> files_;
    const fs::path& work_dir_;
    std::uint64_t dictionary_;
    std::atomic<std::size_t> next_{0};
};

static Content::Kind kind_of(const std::span<const std::uint8_t> start) {
    const auto begins = [start](const std::string_view magic) { return start.size() >= magic.size() && std::memcmp(start.data(), magic.data(), magic.size()) == 0; };
    if (begins("MZ") || begins("\x7F" "ELF") || begins("\xCF\xFA\xED\xFE") || begins("\xCE\xFA\xED\xFE") || begins("\xCA\xFE\xBA\xBE")) {
        return Content::Kind::Code;
    }
    const bool text = std::ranges::none_of(start, [](const std::uint8_t c) { return c < 9 || (c > 13 && c < 32 && c != 27) || c == 127; });
    return text ? Content::Kind::Text : Content::Kind::Other;
}

// whether the bytes of a piece are spread as evenly as those of compressed data
static bool is_dense(const std::span<const std::uint8_t> piece) {
    std::array<std::uint32_t, 256> counts{};
    for (const std::uint8_t b : piece) ++counts[b];
    double bits = 0;
    for (const std::uint32_t n : counts) {
        if (n > 0) bits -= n * std::log2(static_cast<double>(n) / static_cast<double>(piece.size()));
    }
    return bits > 7.9 * static_cast<double>(piece.size());
}

// size, checksum and kind of the files as they are now
static std::vector<Content> current_content(const std::vector<SevenZipStream>& streams) {
    std::vector<Content> files(streams.size());
    constexpr std::size_t kRun = 16;
    constexpr std::size_t kDensePiece = 64 << 10;
    run_parallel((files.size() + kRun - 1) / kRun, [&](const std::size_t run) {
        Bytes buffer(kPiece);
        for (std::size_t i = run * kRun; i < std::min(files.size(), (run + 1) * kRun); ++i) {
            Content& f = files[i];
            f.path = streams[i].data;
            std::ifstream in(f.path, std::ios::binary);
            if (!in) throw std::runtime_error("can't read " + f.path.string());
            for (;;) {
                check_stop();
                in.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
                const auto n = static_cast<std::size_t>(in.gcount());
                if (f.size == 0) f.kind = kind_of(std::span(buffer).first(std::min<std::size_t>(n, 4096)));
                f.crc = libdeflate_crc32(f.crc, buffer.data(), n);
                f.size += n;
                for (std::size_t at = 0; at + kDensePiece <= n; at += kDensePiece) {
                    if (is_dense(std::span(buffer).subspan(at, kDensePiece))) f.dense += kDensePiece;
                }
                if (n < buffer.size()) break;
            }
        }
    });
    return files;
}

// the files in blocks of a kind: a little of another kind in between costs less than a block of its own
static std::vector<std::pair<std::size_t, std::size_t>> blocks_by_kind(const std::vector<Content>& files) {
    constexpr std::uint64_t kSmallest = 64 << 10;
    constexpr std::size_t kMost = 32;
    struct Run {
        std::size_t first, last;
        std::uint64_t size;
        Content::Kind kind;
    };
    std::vector<Run> runs;
    for (std::size_t i = 0; i < files.size(); ++i) {
        if (!runs.empty() && (runs.back().kind == files[i].kind || files[i].size == 0)) {
            runs.back().last = i + 1;
            runs.back().size += files[i].size;
        } else {
            runs.push_back({i, i + 1, files[i].size, files[i].kind});
        }
    }
    std::vector<Run> merged;
    for (const Run& run : runs) {
        if (!merged.empty() && (run.size < kSmallest || merged.back().size < kSmallest || merged.back().kind == run.kind)) {
            if (run.size > merged.back().size) merged.back().kind = run.kind;
            merged.back().last = run.last;
            merged.back().size += run.size;
        } else {
            merged.push_back(run);
        }
    }
    std::vector<std::pair<std::size_t, std::size_t>> blocks;
    if (merged.size() > kMost) return blocks;
    for (const Run& run : merged) blocks.emplace_back(run.first, run.last);
    return blocks;
}

// what is worth running over the whole of a range, going by trials on a part of it
static std::vector<Method> methods_for(const std::span<const Content> files, const FilterSet& filters, const bool arm64) {
    Joined joined(files);
    const Trials trials(joined.size(), [&joined](const std::uint64_t at, const std::span<std::uint8_t> out) {
        joined.seek(at);
        joined.read(out);
    });
    // LZMA2 spends 11 bytes on every packed 64 KiB and saves about 180 on one that it can store as it is
    std::uint64_t dense = 0;
    for (const Content& f : files) dense += f.dense;
    const lzma_vli lzma = dense > joined.size() / 64 ? LZMA_FILTER_LZMA2 : LZMA_FILTER_LZMA1EXT;
    const bool little = joined.size() < 8 << 20;
    std::vector<Method> methods{{.lzma=lzma, .model=trials.best_model({})}};
    // no filter helps what is compressed already
    if (dense > joined.size() / 10 * 9) return methods;
    const auto all = filters.all();
    const std::size_t best = trials.best_filter(all);
    // where a few bytes decide, trials miss some filters that win
    const bool tiny = joined.size() < 256 << 10;
    const bool code = arm64 || std::ranges::any_of(files, [](const Content& f) { return f.kind == Content::Kind::Code; });
    for (std::size_t i = 1; i < all.size(); ++i) {
        if (!tiny && i != best) continue;
        const auto& front = all[i];
        // only 7-Zip 23 and later read it
        if (front[0].id == LZMA_FILTER_ARM64 && !code) continue;
        const bool x86 = front[0].id == LZMA_FILTER_X86;
        // the three more streams of BCJ2 only weigh on little code
        if (x86) methods.push_back({.kind=Method::Kind::Bcj2, .lzma=lzma});
        if (!x86 || little) methods.push_back({.lzma=lzma, .front=front, .model=trials.best_model(front)});
    }
    for (std::size_t i = methods.size(); little && i-- > 0;) {
        methods.push_back(methods[i]);
        methods.back().lzma = lzma == LZMA_FILTER_LZMA2 ? LZMA_FILTER_LZMA1EXT : LZMA_FILTER_LZMA2;
    }
    std::uint64_t text = 0;
    for (const Content& f : files) text += f.kind == Content::Kind::Text ? f.size : 0;
    if (text >= joined.size() / 10 * 8) {
        for (const unsigned order : {6u, 8u, 12u, 16u, 24u, 32u}) methods.push_back({.kind=Method::Kind::Ppmd, .order=order});
    }
    return methods;
}

struct Task {
    Range* range;
    std::size_t method;
    std::uint64_t memory;
    bool started = false;
};

// for the encoders at work on one archive at the same time
static std::uint64_t encoder_memory() {
    constexpr std::uint64_t kGiB = 1ull << 30;
    return kSmallAddressSpace ? kGiB : std::max(2 * kGiB, lzma_physmem() / 4);
}

// the largest first, as many at a time as there is memory for
static void run_tasks(std::vector<Task>& tasks, const std::function<void(const Task&)>& run) {
    std::ranges::stable_sort(tasks, std::ranges::greater{}, [](const Task& t) { return t.range->size; });
    const std::uint64_t memory = encoder_memory();
    std::mutex mutex;
    std::uint64_t used = 0;
    run_parallel(tasks.size(), [&](std::size_t) {
        for (;;) {
            Task* next = nullptr;
            {
                const std::lock_guard lock(mutex);
                const auto it = std::ranges::find_if(tasks, [&](const Task& t) {
                    return !t.started && (used == 0 || used + t.memory <= memory);
                });
                if (it == tasks.end()) return;
                next = &*it;
                next->started = true;
                used += next->memory;
            }
            check_stop();
            run(*next);
            const std::lock_guard lock(mutex);
            used -= next->memory;
        }
    });
}

static std::string describe(const Block& block) {
    std::string text;
    for (const Coder& coder : block.coders) {
        constexpr std::string_view kDigits = "0123456789abcdef";
        text += text.empty() ? "" : "+";
        for (const Bytes* const bytes : {&coder.method, &coder.properties}) {
            if (bytes == &coder.properties && !bytes->empty()) text += ":";
            for (const std::uint8_t b : *bytes) text += {kDigits[b >> 4], kDigits[b & 15]};
        }
    }
    return text;
}

/**
 * @brief The blocks that hold every file once in the least space, among those of the source and the ranges.
 */
static std::vector<const Packed*> smallest_blocks(const std::size_t files, const std::vector<Packed>& source,
                                                  const std::vector<std::unique_ptr<Range>>& ranges) {
    struct Step {
        std::size_t first, last;
        const Packed* packed;
    };
    std::vector<Step> steps;
    for (const auto& range : ranges) {
        if (range->best.total != kUnknown) steps.push_back({range->first, range->last, &range->best});
    }
    std::size_t first = 0;
    for (const Packed& block : source) {
        steps.push_back({first, first + block.block.files, &block});
        first += block.block.files;
    }
    std::ranges::stable_sort(steps, {}, [](const Step& s) { return s.last; });
    std::vector<std::uint64_t> cost(files + 1, kUnknown);
    std::vector<const Step*> through(files + 1, nullptr);
    cost[0] = 0;
    for (const Step& step : steps) {
        if (cost[step.first] == kUnknown) continue;
        const std::uint64_t total = cost[step.first] + cost_of(*step.packed);
        if (total < cost[step.last]) {
            cost[step.last] = total;
            through[step.last] = &step;
        }
    }
    std::vector<const Packed*> blocks;
    for (std::size_t at = files; at > 0; at = through[at]->first) blocks.push_back(through[at]->packed);
    std::ranges::reverse(blocks);
    return blocks;
}

static void copy_range(const fs::path& from, const std::uint64_t at, std::uint64_t n, std::ofstream& out) {
    std::ifstream in(from, std::ios::binary);
    in.seekg(static_cast<std::streamoff>(at));
    std::vector<char> buffer(kPiece);
    while (n > 0) {
        check_stop();
        const auto step = static_cast<std::streamsize>(std::min<std::uint64_t>(n, buffer.size()));
        if (!in.read(buffer.data(), step)) throw std::runtime_error("can't read " + from.string());
        out.write(buffer.data(), step);
        n -= static_cast<std::uint64_t>(step);
    }
}

// reads the result back: the same list of files, and each one with the content it should have
static std::string compare(const SevenZipManifest& m, const Header& expected, const std::vector<const Packed*>& blocks,
                           const std::vector<Content>& files, const fs::path& output) {
    std::string why;
    const auto result = read_header(output, why);
    if (!result) return "it doesn't read back: " + why;
    if (result->version != m.header->version || result->before != m.header->before || result->section != m.header->section) {
        return "different list of files";
    }
    if (result->blocks.size() != blocks.size() || result->streams.size() != expected.streams.size()) return "different blocks";
    std::vector<bool> copied;
    for (std::size_t i = 0; i < blocks.size(); ++i) {
        copied.insert(copied.end(), blocks[i]->block.files, blocks[i]->parts.empty());
        if (blocks[i]->parts.empty() &&
            !same_file_range(m.source, blocks[i]->block.pack_at, output, result->blocks[i].pack_at, blocks[i]->block.pack_size())) {
            return "a block changed although it was to be copied";
        }
    }
    std::uint64_t size = 0;
    std::uint32_t crc = 0;
    std::ifstream in;
    Bytes want;
    const auto each = [&](const std::size_t i) -> Take {
        size = 0;
        crc = 0;
        in.close();
        in.clear();
        if (!copied[i]) in.open(files[i].path, std::ios::binary);
        return [&, i](const std::uint8_t* data, const std::size_t n) {
            size += n;
            crc = libdeflate_crc32(crc, data, n);
            if (copied[i]) return true;
            want.resize(n);
            return in.read(reinterpret_cast<char*>(want.data()), static_cast<std::streamsize>(n)) && std::memcmp(want.data(), data, n) == 0;
        };
    };
    return each_stream(output, *result, each, [&](const std::size_t i) {
        const Stream &s = expected.streams[i], &r = result->streams[i];
        return size == s.size && crc == s.crc && r.size == s.size && r.crc == s.crc;
    });
}

static void rewrite(const SevenZipManifest& m, const fs::path& output, const fs::path& work_dir, const std::string_view tag) {
    const std::vector<Content> files = current_content(m.streams);
    std::vector<Packed> source;
    std::uint64_t dictionary = kDictionary;
    bool arm64 = false;
    for (const Block& block : m.header->blocks) {
        arm64 |= std::ranges::any_of(block.coders, [](const Coder& c) { return c.method == kArm64; });
        source.push_back({.block=block, .parts={}, .total=block.pack_size()});
        dictionary = std::clamp(block.dictionary(), dictionary, kLargestDictionary);
    }

    std::vector<std::unique_ptr<Range>> ranges;
    const auto add = [&](const std::size_t first, const std::size_t last) {
        if (std::ranges::any_of(ranges, [&](const auto& r) { return r->first == first && r->last == last; })) return;
        auto range = std::make_unique<Range>();
        range->first = first;
        range->last = last;
        for (std::size_t i = first; i < last; ++i) range->size += files[i].size;
        if (range->size > 0) ranges.push_back(std::move(range));
    };
    add(0, files.size());
    // with blocks of a few files each, one for all of them wins by far
    constexpr std::size_t kMostBlocks = 64;
    if (source.size() <= kMostBlocks) {
        std::size_t first = 0;
        for (const Packed& block : source) {
            add(first, first + block.block.files);
            first += block.block.files;
        }
    }
    for (const auto& [first, last] : blocks_by_kind(files)) add(first, last);

    const FilterSet filters;
    run_parallel(ranges.size(), [&](const std::size_t i) {
        ranges[i]->methods = methods_for(std::span(files).subspan(ranges[i]->first, ranges[i]->last - ranges[i]->first), filters, arm64);
    });
    Packer packer(files, work_dir, dictionary);
    std::vector<Task> tasks;
    for (const auto& range : ranges) {
        for (std::size_t i = 0; i < range->methods.size(); ++i) {
            tasks.push_back({.range=range.get(), .method=i, .memory=packer.memory(*range, range->methods[i])});
        }
    }
    run_tasks(tasks, [&packer](const Task& task) { packer.pack(*task.range, task.method); });
    for (const auto& range : ranges) {
        Logger::log(LogLevel::Debug, "7z files " + std::to_string(range->first) + "-" + std::to_string(range->last) + ", " +
                    std::to_string(range->size) + " bytes: " + (range->best.total == kUnknown ? "-" : std::to_string(range->best.total)) +
                    " with " + describe(range->best.block), tag);
    }

    const auto blocks = smallest_blocks(files.size(), source, ranges);
    Header header = *m.header;
    header.blocks.clear();
    header.streams.clear();
    std::ofstream out(output, std::ios::binary | std::ios::trunc);
    if (!out) throw std::runtime_error("can't create " + output.string());
    const Bytes hole(kStart);
    out.write(reinterpret_cast<const char*>(hole.data()), kStart);
    std::uint64_t packed = 0;
    for (const Packed* const block : blocks) {
        for (std::size_t i = 0; i < block->block.files; ++i) {
            const std::size_t k = header.streams.size();
            const bool copied = block->parts.empty();
            header.streams.push_back({.size=copied ? m.streams[k].size : files[k].size, .crc=copied ? m.streams[k].crc : files[k].crc});
        }
        header.blocks.push_back(block->block);
        if (block->parts.empty()) copy_range(m.source, block->block.pack_at, block->total, out);
        for (std::size_t i = 0; i < block->parts.size(); ++i) copy_range(block->parts[i], 0, block->block.pack_sizes[i], out);
        packed += block->total;
    }
    const auto [end, start] = write_header(header, packed);
    out.write(reinterpret_cast<const char*>(end.data()), static_cast<std::streamsize>(end.size()));
    out.seekp(0);
    out.write(reinterpret_cast<const char*>(start.data()), static_cast<std::streamsize>(start.size()));
    out.close();
    if (!out) throw std::runtime_error("can't write " + output.string());
    if (const std::string difference = compare(m, header, blocks, files, output); !difference.empty()) {
        throw std::runtime_error("the rebuilt 7z was refused: " + difference);
    }
}

} // namespace sevenzip

std::optional<SevenZipManifest> read_sevenzip_manifest(const fs::path& input, const fs::path& dest_dir, std::string& why) {
    auto header = sevenzip::read_header(input, why);
    if (!header) return std::nullopt;
    if (header->streams.empty() || std::ranges::any_of(header->blocks, [](const auto& b) { return b.files == 0 || b.size() == 0; })) {
        why = "nothing in it to compress";
        return std::nullopt;
    }
    SevenZipManifest m;
    m.source = input;
    m.streams.resize(header->streams.size());
    ExtractionPaths paths(dest_dir);
    std::vector<const std::string*> names;
    for (const auto& file : header->files) {
        if (!file.has_stream) continue;
        SevenZipStream& s = m.streams[names.size()];
        s.size = header->streams[names.size()].size;
        s.processable = s.size > 0 && sevenzip::is_plain_file(file);
        if (s.processable) s.data = paths.next(file.name);
        names.push_back(&file.name);
    }
    paths.create_folders();
    unique_FILE file;
    std::uint64_t size = 0;
    const auto each = [&](const std::size_t i) -> sevenzip::Take {
        size = 0;
        file = create_entry_file(m.streams[i].data, *names[i], dest_dir, i);
        if (!file) return {};
        return [&, i](const std::uint8_t* data, const std::size_t n) {
            size += n;
            m.streams[i].crc = libdeflate_crc32(m.streams[i].crc, data, n);
            return std::fwrite(data, 1, n, file.get()) == n;
        };
    };
    why = sevenzip::each_stream(input, *header, each, [&](const std::size_t i) {
        return std::fclose(file.release()) == 0 && size == m.streams[i].size &&
               header->streams[i].crc.value_or(m.streams[i].crc) == m.streams[i].crc;
    });
    if (!why.empty()) return std::nullopt;
    m.header = std::make_shared<const sevenzip::Header>(std::move(*header));
    return m;
}

std::vector<fs::path> sevenzip_manifest_files(const SevenZipManifest& manifest) {
    std::vector<fs::path> files;
    for (const auto& stream : manifest.streams) {
        if (stream.processable) files.push_back(stream.data);
    }
    return files;
}

void rewrite_sevenzip(const SevenZipManifest& manifest, const fs::path& output, const std::string_view tag) {
    const fs::path work_dir = make_temp_dir_for(output, "blocks");
    try {
        sevenzip::rewrite(manifest, output, work_dir, tag);
        cleanup_temp_dir(work_dir, tag);
    } catch (...) {
        cleanup_temp_dir(work_dir, tag);
        std::error_code ec;
        fs::remove(output, ec);
        throw;
    }
}

} // namespace chisel
