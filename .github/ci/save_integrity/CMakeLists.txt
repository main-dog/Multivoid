cmake_minimum_required(VERSION 3.20)
project(save_integrity LANGUAGES C CXX)
set(mod "${CMAKE_CURRENT_LIST_DIR}/../../../src/votv-coop")
add_library(miniz_save STATIC "${mod}/third_party/miniz/miniz.c")
target_include_directories(miniz_save PUBLIC "${mod}/third_party/miniz")
target_compile_definitions(miniz_save PUBLIC MINIZ_NO_ZLIB_COMPATIBLE_NAMES)
add_executable(save_integrity test.cpp
    "${mod}/src/coop/items/inventory_wire.cpp"
    "${mod}/src/coop/items/inventory_wire_selftest.cpp"
    "${mod}/src/coop/net/blob_chunks.cpp"
    "${mod}/src/coop/items/save_record_wire.cpp"
    "${mod}/src/coop/player/player_profile_store.cpp"
    "${mod}/src/coop/save/save_guard.cpp"
    "${mod}/src/coop/text/utf8_codec.cpp"
    "${mod}/src/coop/atomic_file/atomic_file.cpp")
target_compile_features(save_integrity PRIVATE cxx_std_20)
target_link_libraries(save_integrity PRIVATE miniz_save)
target_compile_options(save_integrity PRIVATE /utf-8 /EHsc)
target_compile_definitions(save_integrity PRIVATE NOMINMAX)
target_include_directories(save_integrity PRIVATE "${CMAKE_CURRENT_LIST_DIR}/../blob_chunks/stubs" "${mod}/include")
enable_testing()
add_executable(save_feedback feedback.cpp
    "${mod}/src/coop/save/save_notice.cpp"
    "${mod}/src/coop/save/save_indicator_suppress.cpp")
target_compile_features(save_feedback PRIVATE cxx_std_20)
target_compile_options(save_feedback PRIVATE /utf-8 /EHsc)
target_compile_definitions(save_feedback PRIVATE NOMINMAX)
target_include_directories(save_feedback PRIVATE "${CMAKE_CURRENT_LIST_DIR}/stubs" "${mod}/include")
foreach(name keyless-reload keyless-ambiguous capture-animation capture-hint save-result save-denial save-scratch)
    add_test(NAME ${name} COMMAND save_feedback ${name})
endforeach()
add_executable(send_rate_test send_rate_test.cpp
    "${mod}/src/coop/net/send_rate_control.cpp")
target_compile_features(send_rate_test PRIVATE cxx_std_20)
target_compile_options(send_rate_test PRIVATE /utf-8 /EHsc)
target_compile_definitions(send_rate_test PRIVATE NOMINMAX)
target_include_directories(send_rate_test PRIVATE "${CMAKE_CURRENT_LIST_DIR}/stubs" "${mod}/include")
add_test(NAME send-rate COMMAND send_rate_test)
add_executable(b02_test b02_test.cpp
    "${mod}/src/coop/props/container_park.cpp")
target_compile_features(b02_test PRIVATE cxx_std_20)
target_compile_options(b02_test PRIVATE /utf-8 /EHsc)
target_compile_definitions(b02_test PRIVATE NOMINMAX)
target_include_directories(b02_test PRIVATE "${CMAKE_CURRENT_LIST_DIR}/stubs" "${mod}/include")
foreach(name b024-park-2x257 b025-break-extract b026-drone-policy)
    add_test(NAME ${name} COMMAND b02_test ${name})
endforeach()
add_executable(b03_test b03_test.cpp)
add_executable(b02_integration b02_integration.cpp
    "${mod}/src/coop/interactables/drone_sync.cpp"
    "${mod}/src/coop/props/container_writer_watch.cpp")
target_compile_features(b02_integration PRIVATE cxx_std_20)
target_compile_options(b02_integration PRIVATE /utf-8 /EHsc)
target_compile_definitions(b02_integration PRIVATE NOMINMAX)
target_include_directories(b02_integration PRIVATE "${CMAKE_CURRENT_LIST_DIR}/stubs" "${mod}/include")
foreach(name b025-cancelled-drop b026-freeze-retry b026-parked-sack)
    add_test(NAME ${name} COMMAND b02_integration ${name})
endforeach()
target_compile_features(b03_test PRIVATE cxx_std_20)
target_compile_options(b03_test PRIVATE /utf-8 /EHsc)
target_compile_definitions(b03_test PRIVATE NOMINMAX)
target_include_directories(b03_test PRIVATE "${mod}/include")
foreach(name b031-dir-scan b033-loop-guard b034-object-aba b035-overlay-textures)
    add_test(NAME ${name} COMMAND b03_test ${name})
endforeach()
add_executable(b04_test b04_test.cpp
    "${mod}/src/coop/net/udp_port_probe.cpp"
    "${mod}/src/coop/net/blob_chunks.cpp")
target_compile_features(b04_test PRIVATE cxx_std_20)
target_link_libraries(b04_test PRIVATE miniz_save ws2_32)
target_compile_options(b04_test PRIVATE /utf-8 /EHsc)
target_compile_definitions(b04_test PRIVATE NOMINMAX)
target_include_directories(b04_test PRIVATE "${CMAKE_CURRENT_LIST_DIR}/../blob_chunks/stubs" "${mod}/include")
foreach(name b041-udp-port-probe b043-identity-policy b045-cheat-policy b047-spill-policy b047-blob-flood)
    add_test(NAME ${name} COMMAND b04_test ${name})
endforeach()
foreach(test backup partial named-slot profile locked-primary locked-backup collision recovery reuse
             join-main join-caves join-cross-map join-travel join-invalid join-at-host
             travel-refusal travel-clip travel-change
             profile-tree profile-identity profile-bad-wire profile-invalid-disk profile-restart profile-large-v4
             inventory-selftest)
    add_test(NAME ${test} COMMAND save_integrity ${test})
endforeach()
