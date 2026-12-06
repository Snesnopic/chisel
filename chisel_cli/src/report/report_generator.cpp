//
// Created by Giuseppe Francione on 20/09/25.
//

#include "report_generator.hpp"
#include <iostream>
#include <algorithm>
#include <fstream>
#include <sstream>
#include <iomanip>
#include "../cli/cli_parser.hpp"

#ifdef _WIN32

#include <windows.h>

#else

#include <sys/ioctl.h>
#include <unistd.h>

#endif

unsigned get_terminal_width() {
#ifdef _WIN32
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    if (GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &csbi) && csbi.srWindow.Right > csbi.srWindow.Left)
        return csbi.srWindow.Right - csbi.srWindow.Left + 1;
    return 80;
#else
    // a terminal that never got a size reports 0 columns
    winsize w{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &w) == 0 && w.ws_col > 0)
        return w.ws_col;
    return 80;
#endif
}

static std::string csv_escape(const std::string& data) {
    if (data.find_first_of(",\"\n\r") == std::string::npos) {
        return data;
    }
    std::string result;
    result.reserve(data.size() + 4);
    result.push_back('"');
    for (const char c : data) {
        if (c == '"') {
            result.push_back('"'); // escape quote with another quote
        }
        result.push_back(c);
    }
    result.push_back('"');
    return result;
}

void export_csv_report(const std::vector<Result>& results,
                       const std::vector<ContainerResult>& container_results,
                       const std::filesystem::path& output_path,
                       const double total_seconds) {
    std::ofstream out(output_path);
    if (!out) return;

    const auto delta = [](const uintmax_t before, const uintmax_t after) {
        std::ostringstream oss;
        oss << std::fixed << std::setprecision(2)
            << (before ? 100.0 * (1.0 - static_cast<double>(after) / static_cast<double>(before)) : 0.0);
        return oss.str();
    };
    const auto outcome = [](const bool success, const bool replaced, const std::string& skip_reason) {
        return !success ? "FAIL" : !skip_reason.empty() ? "SKIPPED" : replaced ? "OK (replaced)" : "OK (kept)";
    };
    const auto name = [](const std::optional<std::filesystem::path>& p) {
        return p ? p->filename().string() : std::string();
    };

    out << "File,Container,MIME,Before(bytes),After(bytes),Delta(%),Time(s),Result,Details\n";

    auto sorted = results;
    std::ranges::stable_sort(sorted, [](const Result& a, const Result& b) { return a.path < b.path; });
    for (const auto& r : sorted) {
        std::ostringstream osstime;
        osstime << std::fixed << std::setprecision(2) << r.seconds;
        out << csv_escape(r.path.filename().string()) << ","
            << csv_escape(r.inside.empty() ? name(r.container_origin) : r.inside) << ","
            << csv_escape(r.mime) << ","
            << r.size_before << ","
            << r.size_after << ","
            << (r.success ? delta(r.size_before, r.size_after) : "0.00") << ","
            << osstime.str() << ","
            << csv_escape(outcome(r.success, r.replaced, r.skip_reason)) << ","
            << csv_escape(r.success ? r.skip_reason : r.error_msg) << "\n";
    }
    if (!container_results.empty()) {
        out << "\n\nContainer,Inside,Format,Before(bytes),After(bytes),Delta(%),Result,Details\n";
        auto containers = container_results;
        std::ranges::stable_sort(containers, [](const ContainerResult& a, const ContainerResult& b) {
            return a.filename < b.filename;
        });
        for (const auto& c : containers) {
            out << csv_escape(c.filename.filename().string()) << ","
                << csv_escape(c.inside.empty() ? name(c.parent) : c.inside) << ","
                << csv_escape(c.format) << ","
                << c.size_before << ","
                << c.size_after << ","
                << (c.success ? delta(c.size_before, c.size_after) : "0.00") << ","
                << csv_escape(outcome(c.success, c.size_after < c.size_before, c.skip_reason)) << ","
                << csv_escape(c.success ? c.skip_reason : c.error_msg) << "\n";
        }
    }

    out << "\n\nTotal amount of time\n";
    out << std::fixed << std::setprecision(2) << total_seconds << " seconds\n";
}
