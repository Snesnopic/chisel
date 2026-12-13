#ifndef CHISEL_MIME_PROCESSOR_HPP
#define CHISEL_MIME_PROCESSOR_HPP

#include "processor.hpp"
#include <memory>
#include <vector>
#include <string>
#include <variant>
#include <array>

namespace chisel {

struct TextChunk {
    std::string text;
};

struct Base64Chunk {
    std::size_t file_index;
};

using MimeChunk = std::variant<TextChunk, Base64Chunk>;

struct MimeState {
    std::vector<MimeChunk> chunks;
    std::string line_break = "\r\n"; ///< the file's own, for the re-encoded base64 lines
};

class MimeProcessor : public ContainerProcessor {
public:
    [[nodiscard]] std::string_view get_name() const noexcept override {
        return "MimeProcessor";
    }

    [[nodiscard]] std::span<const std::string_view, std::dynamic_extent>
    get_supported_mime_types() const noexcept override {
        static constexpr std::array<std::string_view, 4> mimes = {
            "message/rfc822",
            "application/vnd.ms-outlook",
            "multipart/related",
            "message/x-mixed-replace"
        };
        return {mimes};
    }

    [[nodiscard]] std::span<const std::string_view, std::dynamic_extent>
    get_supported_extensions() const noexcept override {
        static constexpr std::array<std::string_view, 6> exts = {
            ".eml", ".msg", ".mht", ".mhtml", ".mbx", ".emlx"
        };
        return {exts};
    }

    [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
    return FileCategory::Document;
    }

    [[nodiscard]] bool can_extract_contents() const noexcept override { return true; }

    std::optional<ExtractedContent> prepare_extraction(
        const std::filesystem::path& input_path) override;

    std::filesystem::path finalize_extraction(const ExtractedContent& content, const ProcessingOptions &options) override;

    /**
     * @brief True for S/MIME and PGP/MIME signed or encrypted messages.
     */
    [[nodiscard]] bool is_signed(const std::filesystem::path& file_path) const override;
};

} // namespace chisel

#endif // CHISEL_MIME_PROCESSOR_HPP
