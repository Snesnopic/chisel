//
// Created by Giuseppe Francione on 31/05/26.
//

/**
 * @file pe_processor.hpp
 * @brief Declares PeProcessor for Windows Portable Executable (PE32/PE32+) files.
 */

#ifndef CHISEL_PE_PROCESSOR_HPP
#define CHISEL_PE_PROCESSOR_HPP

#include <unordered_set>
#include "processor.hpp"
#include <vector>
#include <string>
#include <array>
#include <string_view>
#include <span>
#include <cstdint>

namespace chisel {

    /**
     * @brief Extracts PE resource entries, compacts shrunk .rsrc payloads, and updates PE headers and checksum.
     * @details Falls back to in-place overwrite on non-standard resource layouts and clears Authenticode on edit.
     * @see https://github.com/Snesnopic/chisel/wiki/PeProcessor
     */
    class PeProcessor final : public ContainerProcessor {
    public:
        // --- self-description ---
        [[nodiscard]] std::string_view get_name() const noexcept override {
            return "PeProcessor";
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_mime_types() const noexcept override {
            static constexpr std::array<std::string_view, 2> kMimes = { 
                "application/x-msdownload", 
                "application/vnd.microsoft.portable-executable" 
            };
            return {kMimes.data(), kMimes.size()};
        }

        [[nodiscard]] std::span<const std::string_view> get_supported_extensions() const noexcept override {
            static constexpr std::array<std::string_view, 11> kExts = {
                ".exe", ".dll", ".ocx", ".scr", ".cpl", ".sys", ".drv", ".bpl", ".icl", ".rll", ".vbx"
            };
            return {kExts.data(), kExts.size()};
        }

        [[nodiscard]] constexpr FileCategory get_category(std::string_view) const noexcept override {
            return FileCategory::Document;
        }

        // --- capabilities ---
        [[nodiscard]] bool can_extract_contents() const noexcept override { return true; }

        // --- operations ---

        /**
         * @brief Traverses PE32/PE32+ resources (skipping RT_GROUP_CURSOR/ICON) and extracts leaf payloads to temp dir.
         * @param input_path Path to the source PE file.
         * @return ExtractedContent containing temporary files for each resource found.
         */
        std::optional<ExtractedContent> prepare_extraction(const std::filesystem::path& input_path) override;

        /**
         * @brief Compacts shrunk .rsrc payloads (or overwrites in place), shifts sections/RVAs, and updates checksum.
         * @param content The extracted content structure.
         * @param options Processing options.
         * @return Path to the rebuilt PE file, or empty path if no resource shrank.
         */
        std::filesystem::path finalize_extraction(const ExtractedContent& content, const ProcessingOptions& options) override;

        // --- integrity check ---

        /**
         * @brief True when DataDirectory[4] (Authenticode security table) has non-zero address and size.
         */
        [[nodiscard]] bool is_signed(const std::filesystem::path& file_path) const override;

    private:
#pragma pack(push, 1)
        struct ImageFileHeader {
            uint16_t Machine;
            uint16_t NumberOfSections;
            uint32_t TimeDateStamp;
            uint32_t PointerToSymbolTable;
            uint32_t NumberOfSymbols;
            uint16_t SizeOfOptionalHeader;
            uint16_t Characteristics;
        };

        struct ImageDataDirectory {
            uint32_t VirtualAddress;
            uint32_t Size;
        };

        struct ImageSectionHeader {
            uint8_t Name[8];
            uint32_t VirtualSize;
            uint32_t VirtualAddress;
            uint32_t SizeOfRawData;
            uint32_t PointerToRawData;
            uint32_t PointerToRelocations;
            uint32_t PointerToLinenumbers;
            uint16_t NumberOfRelocations;
            uint16_t NumberOfLinenumbers;
            uint32_t Characteristics;
        };

        struct ImageResourceDirectory {
            uint32_t Characteristics;
            uint32_t TimeDateStamp;
            uint16_t MajorVersion;
            uint16_t MinorVersion;
            uint16_t NumberOfNamedEntries;
            uint16_t NumberOfIdEntries;
        };

        struct ImageResourceDirectoryEntry {
            uint32_t NameOrId;
            uint32_t OffsetToDataOrDirectory;
        };

        struct ImageResourceDataEntry {
            uint32_t OffsetToData;
            uint32_t Size;
            uint32_t CodePage;
            uint32_t Reserved;
        };
#pragma pack(pop)

        struct RsrcEntry {
            ImageResourceDataEntry data_entry;
            std::size_t data_entry_offset; ///< Absolute offset of the ImageResourceDataEntry in the file
            std::string name;
        };

        /// @brief Parsed, validated PE header fields shared by prepare_extraction() and finalize_extraction().
        struct PeLayout {
            uint32_t pe_pos;
            uint16_t magic;             ///< 0x10B (PE32) or 0x20B (PE32+)
            uint32_t data_dir_offset;   ///< absolute file offset of DataDirectory[0]
            uint32_t num_data_dir;
            uint32_t file_alignment;
            uint32_t section_alignment;
            uint32_t section_table_pos; ///< absolute file offset of the section header table
            ImageFileHeader file_header;
            std::vector<ImageSectionHeader> sections;
        };

        /**
         * @brief Computes the 16-bit ones-complement PE checksum (skipping CheckSum at opt_hdr+64) plus file size.
         */
        [[nodiscard]] static uint32_t calculate_pe_checksum(std::span<const uint8_t> raw_data, uint32_t pe_pos);

        /**
         * @brief Translates an RVA to a file offset using max(VirtualSize, SizeOfRawData), or 0 if unmapped.
         */
        [[nodiscard]] static uint32_t rva_to_offset(uint32_t rva, const std::vector<ImageSectionHeader>& sections);

        /**
         * @brief Recursively walks the PE resource tree (max depth 10, each entry visited once), skipping top-level types 12 and 14.
         */
        static void traverse_rsrc(const std::vector<uint8_t>& data, uint32_t rsrc_base_offset,
                                  uint32_t dir_offset, std::vector<RsrcEntry>& rsrc_data,
                                  const std::vector<ImageSectionHeader>& sections,
                                  std::unordered_set<uint64_t>& visited,
                                  const std::string &name = "", int depth = 0);

        /**
         * @brief Validates DOS/PE32/PE32+ headers, alignments, data directories (clamped to 16), and section table.
         * @return std::nullopt if the file isn't a valid PE, or bounds checks fail.
         */
        [[nodiscard]] static std::optional<PeLayout> parse_layout(const std::vector<uint8_t>& raw_data);

        /**
         * @brief Finds the section index containing rva using max(VirtualSize, SizeOfRawData).
         * @return -1 if not found.
         */
        [[nodiscard]] static int find_section_by_rva(const PeLayout& layout, uint32_t rva);
    };

} // namespace chisel

#endif // CHISEL_PE_PROCESSOR_HPP
