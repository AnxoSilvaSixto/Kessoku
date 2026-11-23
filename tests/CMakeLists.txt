add_library(test_helpers STATIC
    shared/test_helpers.cpp
)

target_include_directories(test_helpers PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/shared
)

target_link_libraries(test_helpers PRIVATE kessoku_build_options)

add_executable(library_root_tests
    core/library_root_tests.cpp
)

target_include_directories(library_root_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/src/core/include
    ${CMAKE_CURRENT_SOURCE_DIR}/shared
)

target_link_libraries(library_root_tests PRIVATE kessoku_core test_helpers)

target_link_libraries(library_root_tests PRIVATE kessoku_build_options)

add_test(NAME library_root_tests COMMAND library_root_tests)

kessoku_copy_asan_runtime(library_root_tests)

add_executable(utf8_tests
    core/utf8_tests.cpp
)

target_include_directories(utf8_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/src/core/include
)

target_link_libraries(utf8_tests PRIVATE kessoku_core)

target_link_libraries(utf8_tests PRIVATE kessoku_build_options)

add_test(NAME utf8_tests COMMAND utf8_tests)

kessoku_copy_asan_runtime(utf8_tests)

add_executable(scanner_tests
    library/scanner_tests.cpp
)

target_include_directories(scanner_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/src/core/include
    ${CMAKE_SOURCE_DIR}/src/library/include
    ${CMAKE_CURRENT_SOURCE_DIR}/shared
)

target_link_libraries(scanner_tests PRIVATE kessoku_core kessoku_library test_helpers)

target_link_libraries(scanner_tests PRIVATE kessoku_build_options)

add_test(NAME scanner_tests COMMAND scanner_tests)

kessoku_copy_asan_runtime(scanner_tests)

add_executable(metadata_tests
    library/metadata_tests.cpp
)

target_include_directories(metadata_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/src/core/include
    ${CMAKE_SOURCE_DIR}/src/library/include
    ${CMAKE_CURRENT_SOURCE_DIR}/shared
)

target_link_libraries(metadata_tests PRIVATE kessoku_core kessoku_library test_helpers TagLib::TagLib FLAC::FLAC)

target_link_libraries(metadata_tests PRIVATE kessoku_build_options)

add_test(NAME metadata_tests COMMAND metadata_tests)

kessoku_copy_asan_runtime(metadata_tests)

add_executable(player_tests
    audio/player_tests.cpp
)

target_include_directories(player_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/src/core/include
    ${CMAKE_SOURCE_DIR}/src/audio/include
    ${CMAKE_CURRENT_SOURCE_DIR}/shared
)

target_link_libraries(player_tests PRIVATE kessoku_core kessoku_audio test_helpers FLAC::FLAC)

target_link_libraries(player_tests PRIVATE kessoku_build_options)

add_test(NAME player_tests COMMAND player_tests)

kessoku_copy_asan_runtime(player_tests)

add_executable(transport_position_tests
    ui/transport_position_tests.cpp
)

target_include_directories(transport_position_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/src
)

target_link_libraries(transport_position_tests PRIVATE kessoku_build_options)

add_test(NAME transport_position_tests COMMAND transport_position_tests)

kessoku_copy_asan_runtime(transport_position_tests)

add_executable(format_tests
    audio/format_tests.cpp
)

target_include_directories(format_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/src/core/include
    ${CMAKE_SOURCE_DIR}/src/audio/include
    ${CMAKE_SOURCE_DIR}/src/library/include
    ${CMAKE_CURRENT_SOURCE_DIR}/shared
)

target_link_libraries(format_tests PRIVATE
    kessoku_core
    kessoku_audio
    kessoku_library
    test_helpers
    FLAC::FLAC
    TagLib::TagLib
)

target_link_libraries(format_tests PRIVATE kessoku_build_options)

add_test(NAME format_tests COMMAND format_tests)

kessoku_copy_asan_runtime(format_tests)

add_executable(performance_tests
    performance/performance_tests.cpp
)

target_include_directories(performance_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/core/include
    ${CMAKE_SOURCE_DIR}/src/audio/include
    ${CMAKE_SOURCE_DIR}/src/library/include
    ${CMAKE_CURRENT_SOURCE_DIR}/shared
)

target_link_libraries(performance_tests PRIVATE
    kessoku_core
    kessoku_audio
    kessoku_library
    test_helpers
    FLAC::FLAC
    TagLib::TagLib
)

target_link_libraries(performance_tests PRIVATE kessoku_build_options)

if(KESSOKU_ENABLE_ASAN)
    target_compile_definitions(performance_tests PRIVATE
        KESSOKU_PERFORMANCE_ASAN=1
    )
endif()

add_test(NAME performance_tests COMMAND performance_tests)

set_tests_properties(performance_tests PROPERTIES RUN_SERIAL TRUE)

kessoku_copy_asan_runtime(performance_tests)

# Skips are environment conditions - no exclusive-mode device, symlink tests
# that need elevation or Developer Mode - not passes. Report them as skipped
# so "8/8 passed" cannot hide a suite that never ran; before this, a busy or
# over-rejecting audio path exited 0 and ctest printed Passed.
#
# KESSOKU_STRICT_TESTS=ON turns every skip into a failure. Use it for a
# release gate, where a skipped lifecycle test is not evidence of anything.
option(KESSOKU_STRICT_TESTS
    "Fail any test that reports SKIP instead of reporting it as skipped" OFF)

foreach(_suite IN ITEMS
        library_root_tests utf8_tests scanner_tests metadata_tests
        player_tests transport_position_tests format_tests performance_tests)
    if(KESSOKU_STRICT_TESTS)
        set_tests_properties(${_suite} PROPERTIES
            FAIL_REGULAR_EXPRESSION "SKIP:")
    else()
        # Must match kSkipExitCode in tests/shared/test_skip.h. A suite that
        # skipped and also failed returns 1, so this cannot hide a failure.
        set_tests_properties(${_suite} PROPERTIES
            SKIP_RETURN_CODE 77)
    endif()
endforeach()
