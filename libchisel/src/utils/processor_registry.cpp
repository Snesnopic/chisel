//
// Created by Giuseppe Francione on 19/10/25.
//

#include "processor_registry.hpp"
#include "ape_processor.hpp"
#include "archive_processor.hpp"
#include "asf_processor.hpp"
#include "avi_processor.hpp"
#include "bmp_processor.hpp"
#include "jpeg_processor.hpp"
#include "jxl_processor.hpp"
#include "mkv_processor.hpp"
#include "mp4_processor.hpp"
#include "mpeg_processor.hpp"
#include "mseed_processor.hpp"
#include "odf_processor.hpp"
#include "ogg_processor.hpp"
#include "ooxml_processor.hpp"
#include "pdf_processor.hpp"
#include "png_processor.hpp"
#include "pnm_processor.hpp"
#include "sqlite_processor.hpp"
#include "tiff_processor.hpp"
#include "tga_processor.hpp"
#include "xml_processor.hpp"
#include "data_uri_processor.hpp"
#include "psd_processor.hpp"
#include "tag_processor.hpp"
#include "wavpack_processor.hpp"
#include "webp_processor.hpp"
#include "zopflipng_processor.hpp"
#include "woff2_processor.hpp"
#include "brotli_processor.hpp"
#include "cfbf_processor.hpp"
#include "lzma_processor.hpp"
#include "zstd_processor.hpp"
#include "bzip2_processor.hpp"
#include "ico_processor.hpp"
#include "swf_processor.hpp"
#include "gft_processor.hpp"
#include "rdb_processor.hpp"
#include "icns_processor.hpp"
#include "woff_processor.hpp"
#include "kanzi_processor.hpp"
#include "vcf_processor.hpp"
#include "json_processor.hpp"
#include "mng_processor.hpp"
#include "pcx_processor.hpp"
#include "jp2_processor.hpp"
#include "pe_processor.hpp"
#include "mime_processor.hpp"
#include "lua_processor.hpp"
#include "stl_processor.hpp"
#include "cab_processor.hpp"
#include "gz_processor.hpp"
#include "lz4_processor.hpp"
#include "flacout_processor.hpp"
#include "optigif_processor.hpp"
#include "chd_processor.hpp"
#include "cso_processor.hpp"
#include "gcz_processor.hpp"
#include "rvz_processor.hpp"
#include "dmg_processor.hpp"
#include "caf_processor.hpp"
#include "aac_processor.hpp"
#include "video_processor.hpp"
#include "zarchive_processor.hpp"
#include <algorithm>
#include <cctype>


namespace chisel {

ProcessorRegistry::ProcessorRegistry() {
    processors_.push_back(std::make_unique<WavPackProcessor>());
    processors_.push_back(std::make_unique<ApeProcessor>());
    processors_.push_back(std::make_unique<JpegProcessor>());
    processors_.push_back(std::make_unique<PngProcessor>());
    processors_.push_back(std::make_unique<ZopfliPngProcessor>());
    processors_.push_back(std::make_unique<WebpProcessor>());
    processors_.push_back(std::make_unique<TgaProcessor>());
    processors_.push_back(std::make_unique<TiffProcessor>());
    processors_.push_back(std::make_unique<JxlProcessor>());
    processors_.push_back(std::make_unique<PdfProcessor>());
    processors_.push_back(std::make_unique<ArchiveProcessor>());
    processors_.push_back(std::make_unique<OOXMLProcessor>());
    processors_.push_back(std::make_unique<OdfProcessor>());
    processors_.push_back(std::make_unique<SqliteProcessor>());
    processors_.push_back(std::make_unique<MseedProcessor>());
    processors_.push_back(std::make_unique<MkvProcessor>());
    processors_.push_back(std::make_unique<MpegProcessor>());
    processors_.push_back(std::make_unique<Mp4Processor>());
    processors_.push_back(std::make_unique<AsfProcessor>());
    processors_.push_back(std::make_unique<AviProcessor>());
    processors_.push_back(std::make_unique<TagProcessor>());
    processors_.push_back(std::make_unique<OggProcessor>());
    processors_.push_back(std::make_unique<BmpProcessor>());
    processors_.push_back(std::make_unique<PnmProcessor>());
    processors_.push_back(std::make_unique<XmlProcessor>());
    processors_.push_back(std::make_unique<DataUriProcessor>());
    processors_.push_back(std::make_unique<PsdProcessor>());
    processors_.push_back(std::make_unique<Woff2Processor>());
    processors_.push_back(std::make_unique<BrotliProcessor>());
    processors_.push_back(std::make_unique<CfbfProcessor>());
    processors_.push_back(std::make_unique<LzmaProcessor>());
    processors_.push_back(std::make_unique<ZstdProcessor>());
    processors_.push_back(std::make_unique<Bzip2Processor>());
    processors_.push_back(std::make_unique<IcoProcessor>());
    processors_.push_back(std::make_unique<SwfProcessor>());
    processors_.push_back(std::make_unique<GftProcessor>());
    processors_.push_back(std::make_unique<RdbProcessor>());
    processors_.push_back(std::make_unique<IcnsProcessor>());
    processors_.push_back(std::make_unique<WoffProcessor>());
    processors_.push_back(std::make_unique<KanziProcessor>());
    processors_.push_back(std::make_unique<VcfProcessor>());
    processors_.push_back(std::make_unique<PeProcessor>());
    processors_.push_back(std::make_unique<JsonProcessor>());
    processors_.push_back(std::make_unique<Jp2Processor>());
    processors_.push_back(std::make_unique<MngProcessor>());
    processors_.push_back(std::make_unique<PcxProcessor>());
    processors_.push_back(std::make_unique<MimeProcessor>());
    processors_.push_back(std::make_unique<GzProcessor>());
    processors_.push_back(std::make_unique<Lz4Processor>());
    processors_.push_back(std::make_unique<LuaProcessor>());
    processors_.push_back(std::make_unique<StlProcessor>());
    processors_.push_back(std::make_unique<CabProcessor>());
    processors_.push_back(std::make_unique<FlacoutProcessor>());
    processors_.push_back(std::make_unique<OptigifProcessor>());
    processors_.push_back(std::make_unique<ChdProcessor>());
    processors_.push_back(std::make_unique<CsoProcessor>());
    processors_.push_back(std::make_unique<GczProcessor>());
    processors_.push_back(std::make_unique<RvzProcessor>());
    processors_.push_back(std::make_unique<DmgProcessor>());
    processors_.push_back(std::make_unique<CafProcessor>());
    processors_.push_back(std::make_unique<AacProcessor>());
    processors_.push_back(std::make_unique<VideoProcessor>());
    processors_.push_back(std::make_unique<ZarchiveProcessor>());
}

std::vector<IProcessor*> ProcessorRegistry::find_by_mime(const std::string& mime) const {
    std::vector<IProcessor*> result;
    for (const auto& proc_ptr : processors_) {
        for (const auto supported_mime : proc_ptr->get_supported_mime_types()) {
            if (supported_mime == mime) {
                result.push_back(proc_ptr.get());
            }
        }
    }
    return result;
}

bool ProcessorRegistry::supports_mime(const std::string& mime) const {
    const std::string_view mime_view = mime;

    return std::ranges::any_of(processors_, [mime_view](const auto& proc) {
        const auto mimes = proc->get_supported_mime_types();
        return std::ranges::find(mimes, mime_view) != mimes.end();
    });
}

FileCategory ProcessorRegistry::category(const std::string_view extension) const {
    std::string ext = extension.starts_with('.') ? std::string(extension) : "." + std::string(extension);
    std::ranges::transform(ext, ext.begin(), [](const unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const auto found = find_by_extension(ext);
    return found.empty() ? FileCategory::Unknown : found.front()->get_category(ext);
}

std::set<std::string_view> ProcessorRegistry::zopfli_formats() const {
    std::set<std::string_view> formats;
    for (const auto& proc : processors_) {
        if (const auto format = proc->zopfli_format(); !format.empty()) formats.insert(format);
    }
    return formats;
}

std::vector<IProcessor*> ProcessorRegistry::find_by_extension(const std::string& ext) const {
    std::vector<IProcessor*> result;
    if (ext.empty() || ext[0] != '.') return result;

    auto iequals = [](const std::string_view s1, const std::string_view s2) {
        return std::equal(s1.begin(), s1.end(), s2.begin(), s2.end(),
                          [](const char a, const char b) {
                              return std::tolower(static_cast<unsigned char>(a)) ==
                                     std::tolower(static_cast<unsigned char>(b));
                          });
    };

    for (const auto& proc_ptr : processors_) {
        for (const auto supported_ext : proc_ptr->get_supported_extensions()) {
            if (iequals(supported_ext, ext)) {
                result.push_back(proc_ptr.get());
            }
        }
    }
    return result;
}

} // namespace chisel