//
// Created by Giuseppe Francione on 24/03/26.
//

#include "../../include/cfbf_processor.hpp"
#include "../../include/cfbf_structure.hpp"
#include "../../include/logger.hpp"
#include "../../include/file_type.hpp"
#include "../../include/file_utils.hpp"
#include "../../include/thread_pool.hpp"
#include "../utils/office_pictures.hpp"
#include "../utils/stream_search.hpp"
#include <algorithm>
#include <stdexcept>
#include <filesystem>

#ifdef _WIN32
#include <windows.h>
#include <objbase.h>
#include <shlwapi.h>
#include <string>


#pragma comment(lib, "Ole32.lib")

namespace {

    using Path = std::vector<std::u16string>;

    Path inside(const Path& parent, const wchar_t* name) {
        Path path = parent;
        path.emplace_back(reinterpret_cast<const char16_t*>(name));
        return path;
    }

    // what the right side has to hold in place of a stream of the left one, or nullptr
    const std::vector<uint8_t>* replacement(const chisel::cfbf::Streams& replaced, const Path& path) {
        const auto found = replaced.find(path);
        return found == replaced.end() ? nullptr : &found->second;
    }

    bool verifyIdentical(IStorage& l, IStorage& r, const chisel::cfbf::Streams& replaced, const Path& parent) {
        IEnumSTATSTG* childs;
        if (FAILED(l.EnumElements(0, nullptr, 0, &childs))) {
            throw std::runtime_error("cfbf: cannot enumerate elements for verification");
        }

        ULONG childrenActuallyFetched;
        STATSTG child;
        HRESULT next;
        while (S_OK == (next = childs->Next(1, &child, &childrenActuallyFetched))) {
            if (STGTY_STREAM == child.type) {
                IStream* leftStream;
                if (FAILED(l.OpenStream(child.pwcsName, nullptr, STGM_DIRECT | STGM_READ | STGM_SHARE_EXCLUSIVE, 0, &leftStream))) {
                    CoTaskMemFree(child.pwcsName);
                    return false;
                }

                IStream* rightStream;
                if (FAILED(r.OpenStream(child.pwcsName, nullptr, STGM_DIRECT | STGM_READ | STGM_SHARE_EXCLUSIVE, 0, &rightStream))) {
                    leftStream->Release();
                    CoTaskMemFree(child.pwcsName);
                    return false;
                }

                // both sides through Stat: the enumerator may report times a stream's own Stat leaves out
                STATSTG leftStat, rightStat;
                if (FAILED(leftStream->Stat(&leftStat, STATFLAG_NONAME)) || FAILED(rightStream->Stat(&rightStat, STATFLAG_NONAME))) {
                    leftStream->Release();
                    rightStream->Release();
                    CoTaskMemFree(child.pwcsName);
                    return false;
                }

                const auto* other = replacement(replaced, inside(parent, child.pwcsName));
                if ((other ? other->size() : leftStat.cbSize.QuadPart) != rightStat.cbSize.QuadPart ||
                    leftStat.clsid != rightStat.clsid ||
                    leftStat.ctime.dwHighDateTime != rightStat.ctime.dwHighDateTime ||
                    leftStat.ctime.dwLowDateTime != rightStat.ctime.dwLowDateTime ||
                    leftStat.mtime.dwHighDateTime != rightStat.mtime.dwHighDateTime ||
                    leftStat.mtime.dwLowDateTime != rightStat.mtime.dwLowDateTime) {
                    leftStream->Release();
                    rightStream->Release();
                    CoTaskMemFree(child.pwcsName);
                    return false;
                }

                leftStream->Release();
                rightStream->Release();

            } else if (STGTY_STORAGE == child.type) {
                IStorage* leftStorage;
                if (FAILED(l.OpenStorage(child.pwcsName, nullptr, STGM_DIRECT | STGM_READ | STGM_SHARE_EXCLUSIVE, nullptr, 0, &leftStorage))) {
                    CoTaskMemFree(child.pwcsName);
                    return false;
                }

                IStorage* rightStorage;
                if (FAILED(r.OpenStorage(child.pwcsName, nullptr, STGM_DIRECT | STGM_READ | STGM_SHARE_EXCLUSIVE, nullptr, 0, &rightStorage))) {
                    leftStorage->Release();
                    CoTaskMemFree(child.pwcsName);
                    return false;
                }

                STATSTG rightStat;
                if (FAILED(rightStorage->Stat(&rightStat, STATFLAG_NONAME))) {
                    leftStorage->Release();
                    rightStorage->Release();
                    CoTaskMemFree(child.pwcsName);
                    return false;
                }

                if (child.clsid != rightStat.clsid ||
                    child.ctime.dwHighDateTime != rightStat.ctime.dwHighDateTime ||
                    child.ctime.dwLowDateTime != rightStat.ctime.dwLowDateTime ||
                    child.mtime.dwHighDateTime != rightStat.mtime.dwHighDateTime ||
                    child.mtime.dwLowDateTime != rightStat.mtime.dwLowDateTime) {
                    leftStorage->Release();
                    rightStorage->Release();
                    CoTaskMemFree(child.pwcsName);
                    return false;
                }

                if (!verifyIdentical(*leftStorage, *rightStorage, replaced, inside(parent, child.pwcsName))) {
                    leftStorage->Release();
                    rightStorage->Release();
                    CoTaskMemFree(child.pwcsName);
                    return false;
                }

                leftStorage->Release();
                rightStorage->Release();
            } else {
                CoTaskMemFree(child.pwcsName);
                childs->Release();
                return false;
            }

            CoTaskMemFree(child.pwcsName);
        }
        childs->Release();
        return S_FALSE == next;
    }

    // deep byte-for-byte comparison for raw_equal(), unlike verifyIdentical()'s fast metadata-only check
    bool compareContentIdentical(IStorage& l, IStorage& r, const chisel::cfbf::Streams& replaced, const Path& parent) {
        IEnumSTATSTG* childs;
        if (FAILED(l.EnumElements(0, nullptr, 0, &childs))) {
            return false;
        }

        bool identical = true;
        ULONG childrenActuallyFetched;
        STATSTG child;
        HRESULT next = S_FALSE;
        while (identical && S_OK == (next = childs->Next(1, &child, &childrenActuallyFetched))) {
            if (STGTY_STREAM == child.type) {
                IStream* leftStream;
                IStream* rightStream;
                if (FAILED(l.OpenStream(child.pwcsName, nullptr, STGM_DIRECT | STGM_READ | STGM_SHARE_EXCLUSIVE, 0, &leftStream))) {
                    identical = false;
                } else if (FAILED(r.OpenStream(child.pwcsName, nullptr, STGM_DIRECT | STGM_READ | STGM_SHARE_EXCLUSIVE, 0, &rightStream))) {
                    leftStream->Release();
                    identical = false;
                } else {
                    STATSTG rightStat;
                    std::vector<uint8_t> leftData(static_cast<size_t>(child.cbSize.QuadPart));
                    std::vector<uint8_t> rightData;
                    ULONG leftRead = 0, rightRead = 0;
                    const auto* other = replacement(replaced, inside(parent, child.pwcsName));
                    if (FAILED(rightStream->Stat(&rightStat, STATFLAG_NONAME)) ||
                        rightStat.cbSize.QuadPart != (other ? other->size() : child.cbSize.QuadPart)) {
                        identical = false;
                    } else {
                        rightData.resize(static_cast<size_t>(rightStat.cbSize.QuadPart));
                        identical = SUCCEEDED(leftStream->Read(leftData.data(), static_cast<ULONG>(leftData.size()), &leftRead)) && leftRead == leftData.size() &&
                                    SUCCEEDED(rightStream->Read(rightData.data(), static_cast<ULONG>(rightData.size()), &rightRead)) && rightRead == rightData.size() &&
                                    (other ? *other : leftData) == rightData;
                    }
                    leftStream->Release();
                    rightStream->Release();
                }
            } else if (STGTY_STORAGE == child.type) {
                IStorage* leftStorage;
                IStorage* rightStorage;
                if (FAILED(l.OpenStorage(child.pwcsName, nullptr, STGM_DIRECT | STGM_READ | STGM_SHARE_EXCLUSIVE, nullptr, 0, &leftStorage))) {
                    identical = false;
                } else if (FAILED(r.OpenStorage(child.pwcsName, nullptr, STGM_DIRECT | STGM_READ | STGM_SHARE_EXCLUSIVE, nullptr, 0, &rightStorage))) {
                    leftStorage->Release();
                    identical = false;
                } else {
                    STATSTG rightStat;
                    identical = SUCCEEDED(rightStorage->Stat(&rightStat, STATFLAG_NONAME)) &&
                                child.clsid == rightStat.clsid &&
                                compareContentIdentical(*leftStorage, *rightStorage, replaced, inside(parent, child.pwcsName));
                    leftStorage->Release();
                    rightStorage->Release();
                }
            } else {
                identical = false;
            }
            CoTaskMemFree(child.pwcsName);
        }
        childs->Release();
        return identical && S_FALSE == next;
    }

    IStorage* openStorage(const std::filesystem::path& file) {
        IStorage* storage = nullptr;
        if (SUCCEEDED(StgOpenStorage(file.c_str(), nullptr, STGM_DIRECT | STGM_READ | STGM_SHARE_DENY_WRITE, nullptr, 0, &storage))) {
            return storage;
        }
        // it refuses paths of 260 characters or more, whatever their prefix: those are read from memory
        const auto data = chisel::read_file(file);
        const HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, data.size());
        if (!memory) return nullptr;
        void* bytes = GlobalLock(memory);
        if (!bytes) {
            GlobalFree(memory);
            return nullptr;
        }
        std::copy(data.begin(), data.end(), static_cast<uint8_t*>(bytes));
        GlobalUnlock(memory);
        ILockBytes* lockBytes = nullptr;
        if (FAILED(CreateILockBytesOnHGlobal(memory, TRUE, &lockBytes))) {
            GlobalFree(memory);
            return nullptr;
        }
        // the block may be larger than what was asked for
        ULARGE_INTEGER size;
        size.QuadPart = data.size();
        if (FAILED(lockBytes->SetSize(size)) ||
            FAILED(StgOpenStorageOnILockBytes(lockBytes, nullptr, STGM_DIRECT | STGM_READ | STGM_SHARE_EXCLUSIVE, nullptr, 0, &storage))) {
            storage = nullptr;
        }
        lockBytes->Release();
        return storage;
    }

    // reads source and result through the Windows storage API, a reader independent of chisel's own
    bool sameThroughStorageApi(const std::filesystem::path& source, const std::filesystem::path& result,
                               const chisel::cfbf::Streams& replaced = {}) {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        const bool coInit = SUCCEEDED(hr) || hr == S_FALSE;
        bool same = false;
        IStorage* l = nullptr;
        IStorage* r = nullptr;
        try {
            l = openStorage(source);
            r = openStorage(result);
            if (l && r) {
                // the root's times come from the file system, not its entry (which same_content compares), so only its class id is checked
                STATSTG lStat, rStat;
                same = SUCCEEDED(l->Stat(&lStat, STATFLAG_NONAME)) &&
                       SUCCEEDED(r->Stat(&rStat, STATFLAG_NONAME)) &&
                       lStat.clsid == rStat.clsid &&
                       verifyIdentical(*l, *r, replaced, {}) && compareContentIdentical(*l, *r, replaced, {});
            }
        } catch (const std::exception&) {
            same = false;
        }
        if (l) l->Release();
        if (r) r->Release();
        if (coInit) CoUninitialize();
        return same;
    }

} // anonymous namespace
#endif

namespace chisel {

void CfbfProcessor::recompress(const std::filesystem::path& input,
                               const std::filesystem::path& output,
                               const ProcessingOptions &) {
    Logger::log(LogLevel::Debug, "entering recompress for CFBF optimization", get_name());
    try {
        cfbf::rewrite(input, output);
#ifdef _WIN32
        if (!sameThroughStorageApi(input, output)) {
            throw std::runtime_error("cfbf: the Windows storage API reads the rewritten file differently");
        }
#endif
    } catch (const std::exception& e) {
        const auto name = input.filename().u8string();
        Logger::log(LogLevel::Warning, std::string("CFBF left as is (") + e.what() + "): " + std::string(name.begin(), name.end()), get_name());
        std::filesystem::copy_file(input, output, std::filesystem::copy_options::overwrite_existing);
        return;
    }
    Logger::log(LogLevel::Debug, "exiting recompress for CFBF optimization", get_name());
}

namespace {

/// @brief A picture that is a file of its own, by its place in office::Document::pictures.
struct ExtractedPicture {
    std::size_t index = 0;
    std::filesystem::path file;
};

struct PictureState {
    std::size_t pictures = 0;
    std::vector<ExtractedPicture> files{};
};

// the content of a zlib stream whose size may be wrong where it's written, up to 1 GB
bool inflate(const std::span<const uint8_t> packed, std::vector<uint8_t>& out) {
    const std::size_t most = std::min<std::size_t>(packed.size() * 1032 + 64, std::size_t{1} << 30);
    for (std::size_t limit = packed.size() * 4 + 1024;; limit *= 4) {
        if (decode_zlib_stream(packed, std::min(limit, most), out)) return true;
        if (limit >= most) return false;
    }
}

} // anonymous namespace

std::optional<ExtractedContent> CfbfProcessor::prepare_extraction(const std::filesystem::path& input_path) {
    office::Document document;
    try {
        document = office::open(cfbf::read_streams(input_path, office::is_wanted));
    } catch (const std::exception& e) {
        // recompress() tells about it
        Logger::log(LogLevel::Debug, std::string("Its streams can't be read: ") + e.what(), get_name());
        return std::nullopt;
    }
    for (const auto& why : document.skipped) {
        Logger::log(LogLevel::Info, "Left as they are, " + why + ": " + input_path.filename().string(), get_name());
    }
    if (document.pictures.empty()) return std::nullopt;

    ExtractedContent content;
    content.original_path = input_path;
    content.format = ContainerFormat::Cfbf;
    content.temp_dir = make_temp_dir_for(input_path, "cfbf");
    PictureState state{.pictures = document.pictures.size()};
    for (std::size_t i = 0; i < document.pictures.size(); ++i) {
        const auto& picture = document.pictures[i];
        const auto bytes = office::bytes_of(document, picture);
        content.rebuild_cost += bytes.size();
        if (picture.extension.empty()) continue;
        const auto path = content.temp_dir / (format_index(i) + std::string(picture.extension));
        if (!write_file(path, bytes.data(), bytes.size())) {
            cleanup_temp_dir(content.temp_dir, get_name());
            throw std::runtime_error("Can't write " + path.string());
        }
        content.extracted_files.push_back(path);
        state.files.push_back({.index = i, .file = path});
    }
    content.extras = std::move(state);
    Logger::log(LogLevel::Debug, "Extracted " + std::to_string(content.extracted_files.size()) + " files", get_name());
    return content;
}

std::filesystem::path CfbfProcessor::finalize_extraction(const ExtractedContent& content, const ProcessingOptions& options) {
    const auto* state = std::any_cast<PictureState>(&content.extras);
    if (state == nullptr) throw std::runtime_error("the state of the extraction is lost");
    // compacting it left its streams as they were
    const auto streams = cfbf::read_streams(content.original_path, office::is_wanted);
    const auto document = office::open(streams);
    if (document.pictures.size() != state->pictures) throw std::runtime_error("the file changed since its pictures were taken out");

    std::vector<std::vector<uint8_t>> files(document.pictures.size());
    for (const auto& picture : state->files) {
        auto file = read_file(picture.file);
        if (file.size() < document.pictures[picture.index].size) files[picture.index] = std::move(file);
    }
    cleanup_temp_dir(content.temp_dir, get_name());
    const auto metafile = [&](const std::size_t i) {
        const auto& picture = document.pictures[i];
        std::vector<uint8_t> raw;
        if (!picture.extension.empty() || !inflate(office::bytes_of(document, picture), raw)) return;
        auto packed = smallest_zlib(raw, options.zopfli_iterations(raw.size()));
        if (!packed.empty() && packed.size() < picture.size) files[i] = std::move(packed);
    };
    if (ThreadPool* pool = ThreadPool::current()) {
        pool->parallel_for(files.size(), metafile);
    } else {
        for (std::size_t i = 0; i < files.size(); ++i) metafile(i);
    }
    if (std::ranges::all_of(files, [](const auto& f) { return f.empty(); })) return {};

    const auto changed = office::replace(document, files);
    auto next = streams;
    for (const auto& [path, data] : changed) next[path] = data;
    // the other way round, the new file with the old pictures has to be the old one
    auto rebuilt = office::open(std::move(next));
    if (rebuilt.pictures.size() != document.pictures.size()) throw std::runtime_error("the new pictures read back differently");
    std::vector<std::vector<uint8_t>> old(files.size());
    for (std::size_t i = 0; i < files.size(); ++i) {
        const auto before = office::bytes_of(document, document.pictures[i]);
        const auto now = office::bytes_of(rebuilt, rebuilt.pictures[i]);
        if (!std::ranges::equal(now, files[i].empty() ? before : std::span<const uint8_t>(files[i]))) {
            throw std::runtime_error("the new pictures read back differently");
        }
        if (!files[i].empty()) old[i].assign(before.begin(), before.end());
    }
    if (rebuilt.group && document.group) rebuilt.group->own = document.group->own;
    const auto restored = office::replace(rebuilt, old);
    if (!std::ranges::all_of(restored, [&](const auto& stream) { return stream.second == streams.at(stream.first); }) ||
        !std::ranges::all_of(changed, [&](const auto& stream) { return restored.contains(stream.first); })) {
        throw std::runtime_error("the new pictures can't be told from the old ones");
    }

    const auto output = std::filesystem::temp_directory_path() / temp_name(content.original_path, "_final");
    cfbf::rewrite(content.original_path, output, changed);
#ifdef _WIN32
    if (!sameThroughStorageApi(content.original_path, output, changed)) {
        std::error_code ec;
        std::filesystem::remove(output, ec);
        throw std::runtime_error("the Windows storage API reads the rebuilt file differently");
    }
#endif
    return output;
}

bool CfbfProcessor::raw_equal(const std::filesystem::path& a, const std::filesystem::path& b) const {
#ifdef _WIN32
    return cfbf::same_content(a, b) && sameThroughStorageApi(a, b);
#else
    return cfbf::same_content(a, b);
#endif
}

bool CfbfProcessor::is_signed(const std::filesystem::path& file_path) const {
    // directory entry names are utf-16le
    const auto utf16 = [](const std::string_view name) {
        std::string wide;
        for (const char c : name) {
            wide += c;
            wide += '\0';
        }
        return wide;
    };
    const auto authenticode = utf16("\x05" "DigitalSignature");
    const auto xml_signatures = utf16("_xmlsignatures");
    const auto signatures = utf16("_signatures");
    return file_contains(file_path, {authenticode, xml_signatures, signatures});
}

} // namespace chisel