//
// Created by Giuseppe Francione on 11/06/26.
//

/**
 * @file lua_processor.hpp
 * @brief Debug-info stripper for Lua 5.1, 5.2, and 5.3 compiled bytecode.
 */

#ifndef CHISEL_LUA_PROCESSOR_HPP
#define CHISEL_LUA_PROCESSOR_HPP

#include "processor.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

/**
 * @brief Strips debug sections from Lua 5.1, 5.2, and 5.3 bytecode while preserving opcodes and constants.
 * @details Clears source names, line numbers, local variable names, and upvalue names; skips Lua source.
 * @see https://github.com/Snesnopic/chisel/wiki/LuaProcessor
 */
class LuaProcessor final : public IProcessor {
public:
    // --- self-description ---

    [[nodiscard]] std::string_view get_name() const noexcept override {
        return "LuaProcessor";
    }

    [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
        static constexpr std::array<std::string_view, 1> kMimes = {
            "application/x-lua-bytecode"
        };
        return {kMimes.data(), kMimes.size()};
    }

    [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
        static constexpr std::array<std::string_view, 2> kExts = { ".lua", ".luac" };
        return {kExts.data(), kExts.size()};
    }

    [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
    return FileCategory::Document;
    }

    // --- capabilities ---

    [[nodiscard]] bool can_recompress() const noexcept override { return true; }
    [[nodiscard]] bool can_extract_contents() const noexcept override { return false; }

    // --- operations ---

    /// @brief Strips debug info from Lua 5.1-5.3 bytecode recursively; copies non-bytecode files unchanged.
    void recompress(const std::filesystem::path& input_path,
                    const std::filesystem::path& output_path,
                    const ProcessingOptions& options) override;

    // --- integrity check ---

    /// @brief Strips debug sections from both bytecode files and compares them (raw bytes if non-bytecode).
    [[nodiscard]] bool raw_equal(const std::filesystem::path& a,
                                 const std::filesystem::path& b) const override;
};

} // namespace chisel

#endif // CHISEL_LUA_PROCESSOR_HPP
