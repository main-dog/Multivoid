cmake_minimum_required(VERSION 3.20)
project(save_integrity LANGUAGES CXX)
set(mod "${CMAKE_CURRENT_LIST_DIR}/../../../src/votv-coop")
add_executable(save_integrity test.cpp
    "${mod}/src/coop/player/player_profile_store.cpp"
    "${mod}/src/coop/save/save_guard.cpp"
    "${mod}/src/coop/text/utf8_codec.cpp"
    "${mod}/src/coop/atomic_file/atomic_file.cpp")
target_compile_features(save_integrity PRIVATE cxx_std_20)
target_compile_options(save_integrity PRIVATE /utf-8 /EHsc)
target_compile_definitions(save_integrity PRIVATE NOMINMAX)
target_include_directories(save_integrity PRIVATE "${mod}/include")
enable_testing()
foreach(test backup partial named-slot profile locked-primary locked-backup collision recovery reuse)
    add_test(NAME ${test} COMMAND save_integrity ${test})
endforeach()
