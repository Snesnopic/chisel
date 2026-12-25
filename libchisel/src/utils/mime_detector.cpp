//
// Created by Giuseppe Francione on 11/10/25.
//

#include "../../include/mime_detector.hpp"
#include "../../include/logger.hpp"
#include <aacpacker.hpp>
#include <qadmimes.hpp>
#include <vidclean.hpp>
#include <algorithm>
#include <array>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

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

// apple's compressed images end with a 512-byte trailer, and begin with the first compressed block: a bzip2 or xz one passes for a whole file
bool is_disk_image(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary);
    char trailer[12] = {};
    file.seekg(-512, std::ios::end);
    file.read(trailer, sizeof(trailer));
    constexpr std::string_view kStart("koly\0\0\0\4\0\0\2\0", 12);
    return file.gcount() == sizeof(trailer) && std::string_view(trailer, sizeof(trailer)) == kStart;
}

// adts has no signature but its frames, and an id3 tag in front makes it look like mp3
bool is_adts(const std::filesystem::path& path, const std::string_view mime)
{
    std::string ext = path.extension().string();
    std::ranges::transform(ext, ext.begin(), [](const unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (mime != "audio/mpeg" && ext != ".aac" && ext != ".adts") return false;
    return aacpacker::detect_format(path) == aacpacker::ContainerFormat::adts;
}

// neither raw video nor transport streams have a signature, and .ts is also typescript and qt translations
std::string video_stream(const std::filesystem::path& path)
{
    std::string ext = path.extension().string();
    std::ranges::transform(ext, ext.begin(), [](const unsigned char c) { return static_cast<char>(std::tolower(c)); });
    static constexpr std::array<std::string_view, 9> kExts = {".ts", ".tp", ".m2t", ".h264", ".264", ".avc", ".h265", ".265", ".hevc"};
    if (std::ranges::find(kExts, ext) == kExts.end()) return {};
    switch (vidclean::detect_format(path)) {
        case vidclean::ContainerFormat::mpegts: return "video/mp2t";
        case vidclean::ContainerFormat::annexb_h264: return "video/h264";
        case vidclean::ContainerFormat::annexb_hevc: return "video/h265";
        default: return {};
    }
}

} // namespace

std::string MimeDetector::detect(const std::filesystem::path& path)
{
    try {
        if (is_zarchive(path)) return "application/x-zarchive";
        if (is_disk_image(path)) return "application/x-apple-diskimage";
        if (std::string video = video_stream(path); !video.empty()) return video;
        std::string mime(qadmimes::MimeDetector::detect(path));
        return is_adts(path, mime) ? "audio/aac" : mime;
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