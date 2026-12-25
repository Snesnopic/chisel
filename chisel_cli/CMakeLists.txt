set(CHISEL_CLI_SOURCES
        src/main.cpp
        src/cli/cli_parser.cpp
        src/cli/cli_parser.hpp
        src/report/report_generator.cpp
        src/report/report_generator.hpp
        src/report/run_progress.cpp
        src/report/run_progress.hpp
        src/report/trace_recorder.cpp
        src/report/trace_recorder.hpp
        src/utils/file_scanner.cpp
        src/utils/file_scanner.hpp
        src/utils/console_log_sink.hpp
        src/utils/file_log_sink.hpp
        src/utils/color.hpp
        src/cli/CLI11.hpp
)
if(WIN32)
    list(APPEND CHISEL_CLI_SOURCES chisel.rc)
endif()
add_executable(chisel ${CHISEL_CLI_SOURCES})

# for .rc file
set(PROJECT_VERSION_TWEAK 0)
target_compile_definitions(chisel PRIVATE
        FILEVER_MAJOR=${PROJECT_VERSION_MAJOR}
        FILEVER_MINOR=${PROJECT_VERSION_MINOR}
        FILEVER_PATCH=${PROJECT_VERSION_PATCH}
        FILEVER_TWEAK=${PROJECT_VERSION_TWEAK}
        FILEVER_STR="\"${PROJECT_VERSION}\""
)

target_compile_definitions(chisel PRIVATE
        CHISEL_VERSION="${PROJECT_VERSION}"
)

set_target_properties(chisel PROPERTIES OUTPUT_NAME "chsl")

target_link_libraries(chisel PRIVATE libchisel)
# the manifest comes from chisel.rc
if(WIN32 AND MSVC)
    target_link_options(chisel PRIVATE /MANIFEST:NO)
endif()

target_include_directories(chisel PRIVATE
        $<TARGET_PROPERTY:libchisel,INTERFACE_INCLUDE_DIRECTORIES>
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

# the vendored CLI11 header is third-party code: included as <CLI11.hpp>, it raises no warnings
target_include_directories(chisel SYSTEM PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/cli)

if(WIN32)
    target_compile_definitions(chisel PRIVATE PLATFORM_WINDOWS)
elseif(APPLE)
    target_compile_definitions(chisel PRIVATE PLATFORM_APPLE)
elseif(UNIX AND NOT APPLE)
    target_compile_definitions(chisel PRIVATE PLATFORM_LINUX)
endif()

target_compile_features(chisel PRIVATE cxx_std_20)

set_target_properties(chisel PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR}/bin/$<CONFIG>
)

# Apple's linker ignores the -s that strips the other platforms' release binaries
if(APPLE AND CMAKE_BUILD_TYPE STREQUAL "Release")
    add_custom_command(TARGET chisel POST_BUILD COMMAND ${CMAKE_STRIP} $<TARGET_FILE:chisel> VERBATIM)
endif()

if(NOT WIN32)
    # written by hand; CI checks that it lists every option of --help
    include(GNUInstallDirs)
    install(
            FILES ${CMAKE_CURRENT_SOURCE_DIR}/chsl.1
            DESTINATION ${CMAKE_INSTALL_MANDIR}/man1
            COMPONENT Runtime
    )
endif()
