//
// Created by Giuseppe Francione on 24/03/26.
//

#include "../../include/cfbf_processor.hpp"
#include "../../include/cfbf_structure.hpp"
#include "../../include/logger.hpp"
#include "../../include/file_utils.hpp"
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

                STATSTG rightStat;
                if (FAILED(rightStream->Stat(&rightStat, STATFLAG_NONAME))) {
                    leftStream->Release();
                    rightStream->Release();
                    CoTaskMemFree(child.pwcsName);
                    return false;
                }

                if (child.cbSize.QuadPart != rightStat.cbSize.QuadPart ||
                    child.clsid != rightStat.clsid ||
                    child.ctime.dwHighDateTime != rightStat.ctime.dwHighDateTime ||
                    child.ctime.dwLowDateTime != rightStat.ctime.dwLowDateTime ||
                    child.mtime.dwHighDateTime != rightStat.mtime.dwHighDateTime ||
                    child.mtime.dwLowDateTime != rightStat.mtime.dwLowDateTime) {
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

    // helper to get a long-path compatible wstring for Windows
    std::wstring getLongPath(const std::filesystem::path& p) {
        std::error_code ec;
        auto abs_path = std::filesystem::absolute(p, ec);
        if (ec) return p.wstring();
        std::wstring native = abs_path.wstring();
        // UNC paths (\\server\share\...) need the \\?\UNC\ prefix, not a plain \\?\ prefix
        if (native.size() >= 2 && native[0] == L'\\' && native[1] == L'\\') {
            return L"\\\\?\\UNC\\" + native.substr(2);
        }
        return L"\\\\?\\" + native;
    }

    // reads source and result through the Windows storage API, a reader independent of chisel's own
    bool sameThroughStorageApi(const std::filesystem::path& source, const std::filesystem::path& result) {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        const bool coInit = SUCCEEDED(hr) || hr == S_FALSE;
        bool same = false;
        IStorage* l = nullptr;
        IStorage* r = nullptr;
        try {
            const std::wstring sourcePath = getLongPath(source);
            const std::wstring resultPath = getLongPath(result);
            if (SUCCEEDED(StgOpenStorage(sourcePath.c_str(), nullptr, STGM_DIRECT | STGM_READ | STGM_SHARE_DENY_WRITE, nullptr, 0, &l)) &&
                SUCCEEDED(StgOpenStorage(resultPath.c_str(), nullptr, STGM_DIRECT | STGM_READ | STGM_SHARE_DENY_WRITE, nullptr, 0, &r))) {
                // the root has no parent entry to compare against, so its class id and times are checked here
                STATSTG lStat, rStat;
                same = SUCCEEDED(l->Stat(&lStat, STATFLAG_NONAME)) &&
                       SUCCEEDED(r->Stat(&rStat, STATFLAG_NONAME)) &&
                       lStat.clsid == rStat.clsid &&
                       lStat.ctime.dwHighDateTime == rStat.ctime.dwHighDateTime &&
                       lStat.ctime.dwLowDateTime == rStat.ctime.dwLowDateTime &&
                       lStat.mtime.dwHighDateTime == rStat.mtime.dwHighDateTime &&
                       lStat.mtime.dwLowDateTime == rStat.mtime.dwLowDateTime &&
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