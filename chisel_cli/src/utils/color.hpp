//
// Created by Giuseppe Francione on 26/10/25.
//

#ifndef CHISEL_COLOR_HPP
#define CHISEL_COLOR_HPP

#include <cstdio>
#include <cstdlib>
#include <cstring>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace chisel::color {

inline bool env_non_empty(const char* name) {
#ifdef _WIN32
    char* val = nullptr;
    std::size_t len = 0;
    if (_dupenv_s(&val, &len, name) != 0 || val == nullptr) return false;
    const bool non_empty = val[0] != '\0';
    std::free(val);
    return non_empty;
#else
    const char* val = std::getenv(name);
    return val != nullptr && val[0] != '\0';
#endif
}

inline bool env_equals(const char* name, const char* expected) {
#ifdef _WIN32
    char* val = nullptr;
    std::size_t len = 0;
    if (_dupenv_s(&val, &len, name) != 0 || val == nullptr) return false;
    const bool match = std::strcmp(val, expected) == 0;
    std::free(val);
    return match;
#else
    const char* val = std::getenv(name);
    return val != nullptr && std::strcmp(val, expected) == 0;
#endif
}

// stderr is a terminal that can redraw a line: neither a file, a pipe nor TERM=dumb
inline bool terminal() {
    static const bool on = []() {
        if (env_equals("TERM", "dumb")) return false;
#ifdef _WIN32
        if (_isatty(_fileno(stderr)) == 0) return false;
        // a console shows escape sequences as text unless the shell, or the program, turned them on
        const HANDLE console = GetStdHandle(STD_ERROR_HANDLE);
        DWORD mode = 0;
        if (GetConsoleMode(console, &mode)) SetConsoleMode(console, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
        return true;
#else
        return isatty(STDERR_FILENO) != 0;
#endif
    }();
    return on;
}

inline bool enabled() {
    // no-color.org: any non-empty NO_COLOR disables ANSI colors
    static const bool on = !env_non_empty("NO_COLOR") && terminal();
    return on;
}

inline const char* reset()  { return enabled() ? "\033[0m"  : ""; }
inline const char* red()    { return enabled() ? "\033[31m" : ""; }
inline const char* green()  { return enabled() ? "\033[32m" : ""; }
inline const char* yellow() { return enabled() ? "\033[33m" : ""; }
inline const char* cyan()   { return enabled() ? "\033[36m" : ""; }

} // namespace chisel::color

#endif //CHISEL_COLOR_HPP