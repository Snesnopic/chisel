#include "i18n.hpp"
#include "main_window.hpp"
#include "platform.hpp"
#include "ui.hpp"

#include "chisel_app/session.hpp"
#include "chisel_app/stats.hpp"

#include <windows.h>
#include <commctrl.h>
#include <objbase.h>
#include <shellapi.h>

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace {
    constexpr wchar_t kInstanceMutex[] = L"Local\\Snesnopic.Chisel.SingleInstance";

    bool forward_to_existing(const std::vector<std::filesystem::path>& paths) {
        HWND existing = nullptr;
        // explorer spawns one process per selected item, so wait briefly for the first window
        for (int attempt = 0; attempt < 50 && !existing; ++attempt) {
            existing = FindWindowW(chisel_win::kMainWindowClass, nullptr);
            if (!existing) Sleep(50);
        }
        if (!existing) return false;

        DWORD pid = 0;
        if (GetWindowThreadProcessId(existing, &pid) && pid != 0) AllowSetForegroundWindow(pid);

        std::wstring payload;
        for (const auto& path : paths) {
            payload += path.wstring();
            payload.push_back(L'\0');
        }
        COPYDATASTRUCT cds{};
        cds.dwData = chisel_win::kCopyDataAddPaths;
        cds.cbData = static_cast<DWORD>(payload.size() * sizeof(wchar_t));
        cds.lpData = payload.empty() ? nullptr : payload.data();

        DWORD_PTR result = 0;
        return SendMessageTimeoutW(existing, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&cds),
                                   SMTO_ABORTIFHUNG | SMTO_BLOCK, 5000, &result) != 0;
    }
} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    // the window stays responsive while the run's threads work: they only post messages to it
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE))) return 1;

    // --lang=it or CHISEL_LANG=it picks the language, otherwise Windows' display language does
    std::vector<std::filesystem::path> paths;
    std::wstring language;
    wchar_t env[32] = {};
    if (const DWORD n = GetEnvironmentVariableW(L"CHISEL_LANG", env, 32); n > 0 && n < 32) language = env;
    int argc = 0;
    if (LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc)) {
        for (int i = 1; i < argc; ++i) {
            const std::wstring_view arg = argv[i];
            if (arg.starts_with(L"--lang=")) language = arg.substr(7);
            else paths.emplace_back(arg);
        }
        LocalFree(argv);
    }

    HANDLE instance_mutex = CreateMutexW(nullptr, FALSE, kInstanceMutex);
    if (instance_mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        if (forward_to_existing(paths)) {
            CloseHandle(instance_mutex);
            CoUninitialize();
            return 0;
        }
    }

    chisel_win::init_language(language);

    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_LISTVIEW_CLASSES | ICC_BAR_CLASSES | ICC_STANDARD_CLASSES | ICC_UPDOWN_CLASS};
    InitCommonControlsEx(&icc);
    chisel_win::init_dark_mode_support();

    int exit_code = 0;
    {
        chisel_win::RegistryKeyValueStore store;
        chisel_app::FileStatsStore stats(chisel_win::app_data_folder() / L"stats.tsv");
        chisel_app::Session session(&stats);
        chisel_win::MainWindow window(instance, session, store, stats);
        if (!window.create(show)) {
            if (instance_mutex) CloseHandle(instance_mutex);
            CoUninitialize();
            return 1;
        }

        // files given on the command line, e.g. dropped on the exe or sent from Explorer
        if (!paths.empty()) window.add_paths(std::move(paths));

        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            if (window.pre_translate(msg)) continue;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        exit_code = static_cast<int>(msg.wParam);
    }
    chisel_win::reset_fonts();
    if (instance_mutex) CloseHandle(instance_mutex);
    CoUninitialize();
    return exit_code;
}
