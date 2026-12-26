# kanzi's command-line sources are third-party code compiled into libchisel: their warnings aren't ours
set(KANZI_APP_SOURCES
        ${CMAKE_SOURCE_DIR}/third_party/kanzi-cpp/src/app/BlockCompressor.cpp
        ${CMAKE_SOURCE_DIR}/third_party/kanzi-cpp/src/app/BlockDecompressor.cpp
        ${CMAKE_SOURCE_DIR}/third_party/kanzi-cpp/src/app/InfoPrinter.cpp
)
set_source_files_properties(${KANZI_APP_SOURCES} PROPERTIES
        COMPILE_OPTIONS "$<IF:$<CXX_COMPILER_ID:MSVC>,/w,-w>"
        SKIP_UNITY_BUILD_INCLUSION ON)

# with /EHsc a longjmp out of libjpeg or libpng destroys some C++ objects twice, the logger's lock included
if(MSVC)
    set_source_files_properties(
            src/processors/png_processor.cpp
            src/processors/zopflipng_processor.cpp
            src/utils/audio_metadata_util.cpp
            src/utils/jpeg_transcode.cpp
            src/utils/png_structure.cpp
            PROPERTIES COMPILE_OPTIONS "/EHs;/EHc-" SKIP_UNITY_BUILD_INCLUSION ON)
endif()

set(LIBCHISEL_SOURCES
        include/ape_processor.hpp
        include/archive_processor.hpp
        include/asf_processor.hpp
        include/avi_processor.hpp
        include/event_bus.hpp
        include/events.hpp
        include/file_type.hpp
        include/flacout_processor.hpp
        include/gif_animation_compare.hpp
        include/jpeg_processor.hpp
        include/mime_processor.hpp
        src/processors/mime_processor.cpp
        include/pe_processor.hpp
        include/jxl_processor.hpp
        include/kanzi_processor.hpp
        include/vcf_processor.hpp
        include/json_processor.hpp
        include/mng_processor.hpp
        include/mp4_processor.hpp
        include/optigif_processor.hpp
        include/pcx_processor.hpp
        include/jp2_processor.hpp
        include/log_sink.hpp
        include/logger.hpp
        include/mime_detector.hpp
        include/mkv_processor.hpp
        include/mseed_processor.hpp
        include/odf_processor.hpp
        include/ooxml_processor.hpp
        include/pdf_processor.hpp
        include/png_processor.hpp
        include/processor.hpp
        include/processor_executor.hpp
        include/processor_registry.hpp
        include/random_utils.hpp
        include/sparse_rewrite_util.hpp
        include/sqlite_processor.hpp
        include/thread_pool.hpp
        include/tiff_processor.hpp
        include/wavpack_processor.hpp
        include/webp_processor.hpp
        include/zopflipng_processor.hpp
        src/processors/ape_processor.cpp
        src/processors/archive_processor.cpp
        src/processors/asf_processor.cpp
        src/processors/avi_processor.cpp
        src/processors/flacout_processor.cpp
        src/processors/jpeg_processor.cpp
        src/processors/jxl_processor.cpp
        src/processors/kanzi_processor.cpp
        src/processors/mkv_processor.cpp
        src/processors/mp4_processor.cpp
        src/processors/optigif_processor.cpp
        src/processors/mseed_processor.cpp
        src/processors/odf_processor.cpp
        src/processors/ooxml_processor.cpp
        src/processors/pdf_processor.cpp
        src/processors/pe_processor.cpp
        src/processors/png_processor.cpp
        src/processors/sqlite_processor.cpp
        src/processors/tiff_processor.cpp
        src/processors/vcf_processor.cpp
        src/processors/json_processor.cpp
        src/processors/mng_processor.cpp
        src/processors/pcx_processor.cpp
        src/processors/jp2_processor.cpp
        src/processors/wavpack_processor.cpp
        src/processors/webp_processor.cpp
        src/processors/zopflipng_processor.cpp
        src/utils/logger.cpp
        src/utils/mime_detector.cpp
        src/utils/processor_executor.cpp
        src/utils/processor_registry.cpp
        src/utils/random_utils.cpp
        src/utils/sparse_rewrite_util.cpp
        src/utils/stb_image_impl.cpp
        src/utils/vorbis_stream.hpp
        src/utils/vorbis_stream.cpp
        src/utils/vorbis_reader.hpp
        src/utils/flac_check.hpp
        src/utils/flac_check.cpp
        src/utils/ogg_writer.hpp
        src/utils/opus_pages.cpp
        src/utils/vorbis_reader.cpp
        src/utils/stream_search.hpp
        src/utils/deflate_tune.cpp
        src/utils/stream_search.cpp
        src/utils/thread_pool.cpp
        include/tga_processor.hpp
        src/processors/tga_processor.cpp
        include/file_utils.hpp
        src/utils/file_utils.cpp
        include/archive_manifest.hpp
        src/utils/archive_manifest.cpp
        src/utils/zip_rewriter.cpp
        include/mkv_tracks.hpp
        include/mkv_writer.hpp
        include/tiff_rewriter.hpp
        src/utils/tiff_rewriter.cpp
        src/utils/mkv_tracks.cpp
        src/utils/mkv_writer.cpp
        src/utils/mkv_audio.cpp
        src/utils/mp4_audio.hpp
        src/utils/mp4_audio.cpp
        src/utils/mp4_boxes.hpp
        src/utils/mp4_boxes.cpp
        src/utils/apng_frames.cpp
        src/utils/audio_frames.cpp
        include/audio_metadata_util.hpp
        src/utils/audio_metadata_util.cpp
        src/utils/id3v2_edit.hpp
        src/utils/id3v2_edit.cpp
        src/utils/base64_utils.cpp
        include/jpeg_structure.hpp
        src/utils/jpeg_structure.cpp
        include/jpeg_transcode.hpp
        src/utils/jpeg_huffman.hpp
        src/utils/jpeg_huffman.cpp
        src/utils/jpeg_transcode.cpp
        include/c2pa_manifest.hpp
        src/utils/c2pa_manifest.cpp
        include/png_structure.hpp
        src/utils/png_structure.cpp
        include/cfbf_structure.hpp
        src/utils/cfbf_structure.cpp
        include/mpeg_processor.hpp
        src/processors/mpeg_processor.cpp
        include/ogg_processor.hpp
        src/processors/ogg_processor.cpp
        include/tag_processor.hpp
        src/processors/tag_processor.cpp
        include/bmp_processor.hpp
        src/processors/bmp_processor.cpp
        include/pnm_processor.hpp
        src/processors/pnm_processor.cpp
        include/chisel.hpp
        src/utils/chisel.cpp
        include/xml_processor.hpp
        src/processors/xml_processor.cpp
        include/data_uri.hpp
        src/utils/data_uri.cpp
        include/data_uri_processor.hpp
        src/processors/data_uri_processor.cpp
        include/psd_processor.hpp
        src/processors/psd_processor.cpp
        include/options.hpp
        include/zopfli_compressor.hpp
        src/utils/zopfli_compressor.cpp
        include/woff2_processor.hpp
        src/processors/woff2_processor.cpp
        include/brotli_processor.hpp
        src/processors/brotli_processor.cpp
        include/cfbf_processor.hpp
        src/processors/cfbf_processor.cpp
        include/lzma_processor.hpp
        src/processors/lzma_processor.cpp
        include/zstd_processor.hpp
        src/processors/zstd_processor.cpp
        include/bzip2_processor.hpp
        src/processors/bzip2_processor.cpp
        include/ico_processor.hpp
        src/processors/ico_processor.cpp
        include/swf_processor.hpp
        src/processors/swf_processor.cpp
        include/gft_processor.hpp
        src/processors/gft_processor.cpp
        include/rdb_processor.hpp
        src/processors/rdb_processor.cpp
        include/icns_processor.hpp
        src/processors/icns_processor.cpp
        include/woff_processor.hpp
        src/processors/woff_processor.cpp
        include/gz_processor.hpp
        src/processors/gz_processor.cpp
        include/lua_processor.hpp
        src/processors/lua_processor.cpp
        include/stl_processor.hpp
        src/processors/stl_processor.cpp
        include/cab_processor.hpp
        src/processors/cab_processor.cpp
        include/lz4_processor.hpp
        src/processors/lz4_processor.cpp
        include/chd_processor.hpp
        src/processors/chd_processor.cpp
        include/cso_processor.hpp
        src/processors/cso_processor.cpp
        include/gcz_processor.hpp
        src/processors/gcz_processor.cpp
        include/rvz_processor.hpp
        src/processors/rvz_processor.cpp
        include/dmg_processor.hpp
        src/processors/dmg_processor.cpp
        include/caf_processor.hpp
        src/processors/caf_processor.cpp
        include/aac_processor.hpp
        src/processors/aac_processor.cpp
        include/video_processor.hpp
        src/processors/video_processor.cpp
        include/zarchive_processor.hpp
        src/processors/zarchive_processor.cpp

        ${KANZI_APP_SOURCES}
)
if(ENABLE_OPTIVORBIS)
    corrosion_import_crate(MANIFEST_PATH "rust_bridge/Cargo.toml")
    # corrosion points rust libraries at the command line tools' sdk, which can be newer than the selected xcode links
    if(APPLE)
        set_property(TARGET chisel_optivorbis_bridge-static PROPERTY INTERFACE_LINK_DIRECTORIES "")
    endif()
endif()

# gpu: Metal on Apple platforms that have it (not watchOS), OpenCL elsewhere and on macOS (where it's only used
# when CHISEL_GPU_BACKEND=opencl asks for it); without either a stub, and everything stays on the CPU
option(CHISEL_GPU "Let --gpu hand work to the GPU (Metal on Apple platforms, OpenCL elsewhere)" ON)
set(CHISEL_GPU_METAL OFF)
set(CHISEL_GPU_OPENCL OFF)
if(CHISEL_GPU)
    if(APPLE)
        if(NOT CMAKE_SYSTEM_NAME STREQUAL "watchOS")
            set(CHISEL_GPU_METAL ON)
        endif()
        if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
            set(CHISEL_GPU_OPENCL ON)
        endif()
    else()
        set(CHISEL_GPU_OPENCL ON)
    endif()
endif()
list(APPEND LIBCHISEL_SOURCES include/gpu.hpp)
if(CHISEL_GPU_METAL OR CHISEL_GPU_OPENCL)
    list(APPEND LIBCHISEL_SOURCES src/gpu/gpu.cpp src/gpu/gpu_backend.hpp)
else()
    list(APPEND LIBCHISEL_SOURCES src/gpu/no_gpu.cpp)
endif()
# the kernels are compiled from source when first used, so the build needs no GPU toolchain
if(CHISEL_GPU_METAL)
    enable_language(OBJCXX)
    list(APPEND LIBCHISEL_SOURCES src/gpu/metal_gpu.mm)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/flac_lpc.metal
                 ${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/zopfli_match.metal)
    # one library for every kernel
    file(READ ${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/flac_lpc.metal FLAC_LPC_METAL)
    file(READ ${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/zopfli_match.metal ZOPFLI_MATCH_METAL)
    string(APPEND FLAC_LPC_METAL "\n${ZOPFLI_MATCH_METAL}")
    configure_file(src/gpu/gpu_kernels.hpp.cmake ${CMAKE_CURRENT_BINARY_DIR}/generated/gpu_kernels.hpp @ONLY)
endif()
if(CHISEL_GPU_OPENCL)
    list(APPEND LIBCHISEL_SOURCES src/gpu/opencl_gpu.cpp)
    # windows.h stays out of the unity batches
    set_source_files_properties(src/gpu/opencl_gpu.cpp PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/flac_lpc.cl
                 ${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/zopfli_match.cl)
    file(READ ${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/flac_lpc.cl FLAC_LPC_CL_HEX HEX)
    file(READ ${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/zopfli_match.cl ZOPFLI_MATCH_CL_HEX HEX)
    # a newline between the two programs
    string(APPEND FLAC_LPC_CL_HEX "0a${ZOPFLI_MATCH_CL_HEX}")
    set(_chisel_hex_line "")
    foreach(_i RANGE 23)
        string(APPEND _chisel_hex_line "[0-9a-f][0-9a-f]")
    endforeach()
    string(REGEX REPLACE "(${_chisel_hex_line})" "\\1\n" FLAC_LPC_CL_BYTES "${FLAC_LPC_CL_HEX}")
    string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," FLAC_LPC_CL_BYTES "${FLAC_LPC_CL_BYTES}")
    configure_file(src/gpu/opencl_kernels.hpp.cmake ${CMAKE_CURRENT_BINARY_DIR}/generated/opencl_kernels.hpp @ONLY)
endif()

add_library(libchisel STATIC ${LIBCHISEL_SOURCES})

if(CHISEL_GPU_METAL OR CHISEL_GPU_OPENCL)
    target_include_directories(libchisel PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)
endif()
if(CHISEL_GPU_OPENCL)
    target_compile_definitions(libchisel PRIVATE CHISEL_GPU_HAS_OPENCL)
    # the OpenCL library is opened at run time
    if(NOT WIN32)
        target_link_libraries(libchisel PRIVATE ${CMAKE_DL_LIBS})
    endif()
endif()
if(CHISEL_GPU_METAL)
    target_compile_definitions(libchisel PRIVATE CHISEL_GPU_HAS_METAL)
    # -fmodules records Metal and Foundation in the object file, so whoever links the static library
    # (the XCFramework's users included) gets them without naming them
    set_source_files_properties(src/gpu/metal_gpu.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc;-fmodules;-fcxx-modules")
    target_link_libraries(libchisel PUBLIC "-framework Metal" "-framework Foundation")
endif()

target_compile_definitions(libchisel PRIVATE
        CHISEL_VERSION="${PROJECT_VERSION}"
        CONCURRENCY_DISABLED
)

target_include_directories(libchisel
        PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        PRIVATE
        src
)

# SYSTEM only works right after the target name: third-party headers raise no warnings
target_include_directories(libchisel SYSTEM PRIVATE
        ${libflac_SOURCE_DIR}/include
        ${libflac_BINARY_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/flacoutcpp/include
        ${CMAKE_SOURCE_DIR}/third_party/alacout/include
        ${CMAKE_SOURCE_DIR}/third_party/aacpacker/include
        ${CMAKE_SOURCE_DIR}/third_party/vidclean/include
        ${CMAKE_SOURCE_DIR}/third_party/cavlc2cabac/include
        ${CMAKE_SOURCE_DIR}/third_party/mp3packercpp/third_party/minimp3
        ${CMAKE_SOURCE_DIR}/third_party/optigif/include
        ${libpng_SOURCE_DIR}
        ${libpng_BINARY_DIR}
        ${JPEG_INCLUDE_DIR}
        ${libarchive_SOURCE_DIR}/libarchive
        ${libarchive_BINARY_DIR}/libarchive
        ${libogg_SOURCE_DIR}/include
        ${libogg_BINARY_DIR}/include
        ${qpdf_SOURCE_DIR}/include
        ${qpdf_BINARY_DIR}/include
        ${zopfli_SOURCE_DIR}/include
        ${zopfli_BINARY_DIR}/include
        ${zopfli_SOURCE_DIR}/src/zopflipng
        ${zopfli_SOURCE_DIR}/src
        ${zopfli_SOURCE_DIR}/src/zopfli
        # before libmseed's folder, which holds its own yyjson.h
        ${CMAKE_SOURCE_DIR}/third_party/yyjson/src
        ${libmseed_SOURCE_DIR}
        ${CMAKE_SOURCE_DIR}/third_party/MACLib/Shared
        ${CMAKE_SOURCE_DIR}/third_party/stb
        ${taglib_SOURCE_DIR}
        ${taglib_BINARY_DIR}
        ${CMAKE_SOURCE_DIR}/third_party/bmplib
        ${CMAKE_BINARY_DIR}/bmplib
        ${sqlite3_SOURCE_DIR}
        ${libdeflate_SOURCE_DIR}
        ${CMAKE_SOURCE_DIR}/third_party/libjxl/third_party/brotli/c/include
        ${CMAKE_SOURCE_DIR}/third_party/woff2/include
        ${CMAKE_SOURCE_DIR}/third_party/xz/src/liblzma/api
        ${ZSTD_INCLUDE_DIR}
        ${BZIP2_DIR}
        ${CMAKE_SOURCE_DIR}/third_party/kanzi-cpp/src
        ${CMAKE_SOURCE_DIR}/third_party/openjpeg/src/lib/openjp2
        ${CMAKE_BINARY_DIR}/third_party/openjpeg/src/lib/openjp2
        ${CMAKE_SOURCE_DIR}/third_party/lz4/lib
)

if(ENABLE_OPTIVORBIS)
    target_link_libraries(libchisel PRIVATE chisel_optivorbis_bridge)
endif()

target_link_libraries(libchisel PUBLIC ${CHISEL_LIBS})
# for cfbf processor
if(WIN32)
    target_link_libraries(libchisel PRIVATE ole32)
endif()

target_compile_features(libchisel PRIVATE cxx_std_20)
if(WIN32)
    target_compile_definitions(libchisel PUBLIC LIBARCHIVE_STATIC PLATFORM_WINDOWS)
    # unity builds may put windows.h, and its min/max macros, before any std::min/std::max
    target_compile_definitions(libchisel PRIVATE NOMINMAX)
elseif(APPLE)
    target_compile_definitions(libchisel PUBLIC PLATFORM_APPLE)
elseif(UNIX AND NOT APPLE)
    target_compile_definitions(libchisel PUBLIC PLATFORM_LINUX)
endif()
target_compile_definitions(libchisel PUBLIC TAGLIB_STATIC)

target_compile_definitions(libchisel PRIVATE LZMA_API_STATIC)

add_dependencies(libchisel zlibstatic)
add_dependencies(libchisel mozjpeg)
add_dependencies(libchisel liblzma)
add_dependencies(libchisel lz4_static)
add_dependencies(libchisel libzstd_static)
add_dependencies(libchisel png_static)
add_dependencies(libchisel ogg)
add_dependencies(libchisel FLAC)
add_dependencies(libchisel wavpack)
add_dependencies(libchisel archive_static)
add_dependencies(libchisel thirdparty_webp thirdparty_webpdemux thirdparty_webpmux)
add_dependencies(libchisel libqpdf)
add_dependencies(libchisel libzopfli libzopflipng)
add_dependencies(libchisel jxl jxl_threads)
add_dependencies(libchisel tiff)
add_dependencies(libchisel sqlite3-static)
add_dependencies(libchisel MAC)
add_dependencies(libchisel tag)
add_dependencies(libchisel pugixml)
add_dependencies(libchisel libdeflate_static)
add_dependencies(libchisel mseed_static)
add_dependencies(libchisel brotlicommon brotlidec brotlienc)
add_dependencies(libchisel woff2common woff2dec woff2enc)
add_dependencies(libchisel libkanzi)
add_dependencies(libchisel openjp2)
