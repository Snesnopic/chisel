#ifndef CHISEL_APP_FORMATS_HPP
#define CHISEL_APP_FORMATS_HPP

#include "processor.hpp"

#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace chisel_app {

    // the category each processor declares for its extensions
    using FileKind = chisel::FileCategory;

    FileKind file_kind(std::string_view extension); // with or without the dot, any case
    std::string_view kind_name(FileKind kind);

    // extensions by kind, each list sorted; kinds in alphabetical order, Unknown last
    std::map<FileKind, std::vector<std::string>> group_by_kind(const std::vector<std::string>& extensions);

} // namespace chisel_app

#endif // CHISEL_APP_FORMATS_HPP
