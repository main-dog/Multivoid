cmake_minimum_required(VERSION 3.20)
project(blob_chunks_test LANGUAGES C CXX)

set(mod "${CMAKE_CURRENT_LIST_DIR}/../../../src/votv-coop")

add_library(miniz_test STATIC "${mod}/third_party/miniz/miniz.c")
target_include_directories(miniz_test PUBLIC "${mod}/third_party/miniz")
target_compile_definitions(miniz_test PUBLIC MINIZ_NO_ZLIB_COMPATIBLE_NAMES)

add_executable(blob_chunks_test
    test.cpp
    "${mod}/src/coop/net/blob_chunks.cpp")
target_compile_features(blob_chunks_test PRIVATE cxx_std_20)
target_compile_options(blob_chunks_test PRIVATE /utf-8 /EHsc /W4)
target_compile_definitions(blob_chunks_test PRIVATE NOMINMAX)
# Put stub dir before mod/include only for session.h; blob_chunks.cpp resolves coop/net/session.h
# while still getting real protocol.h and log.h from mod/include.
target_include_directories(blob_chunks_test PRIVATE "${CMAKE_CURRENT_LIST_DIR}/stubs" "${mod}/include")
target_link_libraries(blob_chunks_test PRIVATE miniz_test)

enable_testing()
foreach(name small-raw deflate-70k deflate-256k deflate-512k uncompressible over-512k hostile-headers hostile-flag-flip hostile-len-overflow restart-single-chunk clear-slot)
    add_test(NAME ${name} COMMAND blob_chunks_test ${name})
endforeach()
