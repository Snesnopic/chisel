# needs clang with libFuzzer; configure everything with -fsanitize=address,undefined,fuzzer-no-link
add_executable(chisel_fuzz processor_fuzzer.cpp)
target_link_libraries(chisel_fuzz PRIVATE libchisel)
target_compile_options(chisel_fuzz PRIVATE -fsanitize=fuzzer)
target_link_options(chisel_fuzz PRIVATE -fsanitize=fuzzer)
chisel_warnings(chisel_fuzz)
