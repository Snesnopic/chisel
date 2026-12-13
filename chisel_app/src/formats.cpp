#include "chisel_app/formats.hpp"

#include "processor_registry.hpp"

#include <algorithm>

namespace chisel_app {

    FileKind file_kind(const std::string_view extension) {
        static const chisel::ProcessorRegistry registry;
        return registry.category(extension);
    }

    std::string_view kind_name(const FileKind kind) {
        switch (kind) {
            case FileKind::Archive: return "Archive";
            case FileKind::Audio: return "Audio";
            case FileKind::Database: return "Database";
            case FileKind::Document: return "Document";
            case FileKind::Font: return "Font";
            case FileKind::Image: return "Image";
            case FileKind::Scientific: return "Scientific";
            case FileKind::Video: return "Video";
            case FileKind::Unknown: break;
        }
        return "Unknown";
    }

    std::map<FileKind, std::vector<std::string>> group_by_kind(const std::vector<std::string>& extensions) {
        std::map<FileKind, std::vector<std::string>> groups;
        for (const auto& ext : extensions) groups[file_kind(ext)].push_back(ext);
        for (auto& [kind, list] : groups) std::ranges::sort(list);
        return groups;
    }

} // namespace chisel_app
