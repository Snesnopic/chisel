//
// Created by Giuseppe Francione on 11/10/25.
//

#include "../../include/mime_detector.hpp"
#include "../../include/logger.hpp"
#include <qadmimes.hpp>
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <string>

namespace chisel {

namespace {

// a zarchive opens with a zstd frame or a raw block and ends with its footer's magic; .wua is only cemu's
bool is_zarchive(const std::filesystem::path& path)
{
    std::string ext = path.extension().string();
    std::ranges::transform(ext, ext.begin(), [](const unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (ext == ".wua") return true;
    if (ext != ".zar") return false;
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return false;
    const std::streamoff size = in.tellg();
    if (size < 4) return false;
    unsigned char head[4] = {}, tail[4] = {};
    in.seekg(0);
    in.read(reinterpret_cast<char*>(head), 4);
    in.seekg(size - 4);
    in.read(reinterpret_cast<char*>(tail), 4);
    if (!in) return false;
    const bool zstd = head[0] == 0x28 && head[1] == 0xb5 && head[2] == 0x2f && head[3] == 0xfd;
    const bool footer = tail[0] == 0x16 && tail[1] == 0x9f && tail[2] == 0x52 && tail[3] == 0xd6;
    return zstd || footer;
}

} // namespace

std::string MimeDetector::detect(const std::filesystem::path& path)
{
    try {
        if (is_zarchive(path)) return "application/x-zarchive";
        return std::string(qadmimes::MimeDetector::detect(path));
    } catch (const std::exception& e) {
        Logger::log(LogLevel::Error, "Detection error: " + std::string(e.what()), "MimeDetector");
        return "application/octet-stream";
    }
}

std::string MimeDetector::detect(const std::span<const uint8_t> data)
{
    return std::string(qadmimes::MimeDetector::detect(data));
}

} // namespace chisel