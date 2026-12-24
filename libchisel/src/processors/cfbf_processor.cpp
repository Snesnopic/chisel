//
// Created by Giuseppe Francione on 24/03/26.
//

#include "../../include/cfbf_processor.hpp"
#include "../../include/cfbf_structure.hpp"
#include "../../include/logger.hpp"
#include "../../include/file_utils.hpp"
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

    bool verifyIdentical(IStorage& l, IStorage& r) {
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

                if (leftStat.cbSize.QuadPart != rightStat.cbSize.QuadPart ||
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

                if (!verifyIdentical(*leftStorage, *rightStorage)) {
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
    bool compareContentIdentical(IStorage& l, IStorage& r) {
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
                    if (FAILED(rightStream->Stat(&rightStat, STATFLAG_NONAME)) || rightStat.cbSize.QuadPart != child.cbSize.QuadPart) {
                        identical = false;
                    } else {
                        rightData.resize(static_cast<size_t>(rightStat.cbSize.QuadPart));
                        identical = SUCCEEDED(leftStream->Read(leftData.data(), static_cast<ULONG>(leftData.size()), &leftRead)) && leftRead == leftData.size() &&
                                    SUCCEEDED(rightStream->Read(rightData.data(), static_cast<ULONG>(rightData.size()), &rightRead)) && rightRead == rightData.size() &&
                                    leftData == rightData;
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
                                compareContentIdentical(*leftStorage, *rightStorage);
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
    bool sameThroughStorageApi(const std::filesystem::path& source, const std::filesystem::path& result) {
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
                       verifyIdentical(*l, *r) && compareContentIdentical(*l, *r);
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