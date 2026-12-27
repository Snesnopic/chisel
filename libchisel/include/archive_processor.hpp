//
// Created by Giuseppe Francione on 19/10/25.
//

/**
 * @file archive_processor.hpp
 * @brief Processor for ZIP, TAR, 7z, ISO 9660, CPIO, and ar archives.
 */

#ifndef CHISEL_ARCHIVE_PROCESSOR_HPP
#define CHISEL_ARCHIVE_PROCESSOR_HPP

#include "processor.hpp"
#include "logger.hpp"
#include <array>
#include <string_view>
#include <span>

namespace chisel {

/**
 * @brief Extracts and rebuilds ZIP-based archives via zip_rewriter and other archives via libarchive.
 * @see https://github.com/Snesnopic/chisel/wiki/ArchiveProcessor
 */
class ArchiveProcessor final : public ContainerProcessor {
public:
    // --- self-description ---
    [[nodiscard]] std::string_view get_name() const noexcept override {
        return "ArchiveProcessor";
    }
    [[nodiscard]] std::string_view zopfli_format() const noexcept override { return "zip"; }

    [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
        static constexpr std::array<std::string_view, 17> kMimes = {
            "application/zip",
            "application/x-7z-compressed",
            "application/x-zip-compressed",
            "application/x-tar",
            //"application/gzip", // Handled as filters, not primary formats
            "application/x-iso9660-image",
            "application/x-cpio",
            // "application/x-ms-wim", // Write not supported
            "application/java-archive",
            "application/x-xpinstall",
            "application/vnd.android.package-archive",
            "application/vnd.comicbook+zip",
            "application/vnd.comicbook+tar",
            "application/epub+zip",
            "application/x-archive",
            "image/openraster",
            "application/vnd.google-earth.kmz",
            "application/x-krita",
            "application/vnd.geogebra.file",
        };
        return {kMimes.data(), kMimes.size()};
    }

    [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
        static constexpr std::array<std::string_view, 53> kExts = {
            ".zip", ".tar", ".tgz", ".iso", ".cpio", ".jar", ".xpi", ".apk",
            ".cbz", ".cbt", ".epub", ".a", ".ar", ".lib", ".7z", ".cb7",
            ".air", ".bsz", ".gallery", ".gallerycollection",
            ".galleryitem", ".grs", ".ipa", ".ipsw", ".ita", ".itz", ".nbk",
            ".notebook", ".oex", ".osk", ".pk3", ".stz", ".vlt",
            ".wba", ".wsz", ".xap", ".xl", ".xmz",
            ".kmz", ".vsix", ".nupkg", ".appx", ".bar",
            ".rmskin", ".zipx", ".deb", ".ipk", ".ora", ".kra", ".ggb",
            ".aab", ".ear", ".war"
            // .gz, .tgz handled via MIME; .svgz/.wmz/.emz handled by GzProcessor
        };
        return {kExts.data(), kExts.size()};
    }

    [[nodiscard]] constexpr FileCategory get_category(const std::string_view extension) const noexcept override {
        for (const std::string_view e : {".cbz", ".cbt", ".epub", ".kmz", ".ggb"}) {
            if (extension == e) return FileCategory::Document;
        }
        if (extension == ".ora" || extension == ".kra") return FileCategory::Image;
        return FileCategory::Archive;
    }

    // --- capabilities ---

    /**
     * @brief Reports that archive entry extraction and rebuilding are supported.
     * @return true
     */
    [[nodiscard]] bool can_extract_contents() const noexcept override { return true; }
    /// @brief Reports that finalize_extraction verifies the rebuilt archive against its manifest.
    [[nodiscard]] bool checks_own_rebuild() const noexcept override { return true; }

    // --- operations ---

    /**
     * @brief Extracts regular archive entries to a temp directory using zip_rewriter or libarchive.
     * @param input_path Path to the archive file.
     * @return ExtractedContent with extracted files and manifest, or std::nullopt if unreadable.
     */
    std::optional<ExtractedContent> prepare_extraction(
        const std::filesystem::path& input_path) override;

    /**
     * @brief Rebuilds the archive from its manifest, restores any .rmskin footer, and verifies read-back.
     * @param content ExtractedContent from prepare_extraction.
     * @param options Processing options passed to ZIP rewriting.
     * @return Path to the rebuilt temporary archive file.
     * @throws std::runtime_error if rebuilding, footer writing, or read-back verification fails.
     */
    std::filesystem::path finalize_extraction(const ExtractedContent &content, const ProcessingOptions &options) override;

    // --- integrity check ---

    /**
     * @brief Checks ZIP packages for APK signing blocks or JAR, XPI, APPX, NuGet, and XML signature entries.
     */
    [[nodiscard]] bool is_signed(const std::filesystem::path& file_path) const override;
};

} // namespace chisel

#endif // CHISEL_ARCHIVE_PROCESSOR_HPP