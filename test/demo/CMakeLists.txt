set(target megascan_demo)

option(MS_ENABLE_DPDK_BASELINE "Enable the optional DPDK 24.11 hash benchmark engine" OFF)
option(MS_ENABLE_DAACHORSE_BASELINE "Enable the optional Rust Daachorse benchmark engine" OFF)
set(MS_DPDK_EXPECTED_VERSION "24.11.0" CACHE STRING
    "Exact DPDK baseline version; empty permits an explicitly selected 24.11 patch")

find_package(Threads REQUIRED)
add_library(demo_baseline_engine STATIC baseline_engine.c)
target_include_directories(demo_baseline_engine PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../../ms/include)
target_compile_features(demo_baseline_engine PRIVATE c_std_11)
target_compile_options(demo_baseline_engine PRIVATE
    -O2 -DNDEBUG -Wall -Wextra -fno-profile-arcs -fno-test-coverage)
target_link_libraries(demo_baseline_engine PUBLIC Threads::Threads)
target_compile_definitions(demo_baseline_engine PUBLIC
    MS_DEMO_DPDK_EXPECTED_VERSION="${MS_DPDK_EXPECTED_VERSION}")

set(BASELINE_DPDK_ENABLED 0)
set(BASELINE_DPDK_VERSION "not_built")
set(BASELINE_DAACHORSE_ENABLED 0)
set(BASELINE_DAACHORSE_VERSION "not_built")
if(MS_ENABLE_DPDK_BASELINE)
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
        message(FATAL_ERROR "The DPDK demo baseline requires Linux")
    endif()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(DEMO_DPDK REQUIRED IMPORTED_TARGET libdpdk)
    if(NOT DEMO_DPDK_VERSION MATCHES "^24[.]11([.]|$)")
        message(FATAL_ERROR "DPDK baseline requires the 24.11 series; found ${DEMO_DPDK_VERSION}")
    endif()
    if(NOT MS_DPDK_EXPECTED_VERSION STREQUAL "" AND
       NOT DEMO_DPDK_VERSION STREQUAL MS_DPDK_EXPECTED_VERSION)
        message(FATAL_ERROR "Expected DPDK ${MS_DPDK_EXPECTED_VERSION}; found ${DEMO_DPDK_VERSION}. Select a patch explicitly; do not mix baselines.")
    endif()
    target_compile_definitions(demo_baseline_engine PRIVATE MS_DEMO_HAVE_DPDK=1)
    target_link_libraries(demo_baseline_engine PUBLIC PkgConfig::DEMO_DPDK)
    set(BASELINE_DPDK_ENABLED 1)
    set(BASELINE_DPDK_VERSION "${DEMO_DPDK_VERSION}")
endif()

if(MS_ENABLE_DAACHORSE_BASELINE)
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
        message(FATAL_ERROR "The Daachorse demo baseline currently requires Linux")
    endif()
    find_program(DEMO_CARGO_EXECUTABLE cargo REQUIRED)
    set(DEMO_DAAC_CRATE ${CMAKE_CURRENT_SOURCE_DIR}/daachorse_adapter)
    set(DEMO_DAAC_TARGET_DIR ${CMAKE_CURRENT_BINARY_DIR}/daachorse-target)
    set(DEMO_DAAC_STATIC ${DEMO_DAAC_TARGET_DIR}/release/libdaachorse_adapter.a)
    add_custom_command(OUTPUT ${DEMO_DAAC_STATIC}
        COMMAND ${DEMO_CARGO_EXECUTABLE} build --release --locked
            --manifest-path ${DEMO_DAAC_CRATE}/Cargo.toml
            --target-dir ${DEMO_DAAC_TARGET_DIR}
        DEPENDS ${DEMO_DAAC_CRATE}/Cargo.toml ${DEMO_DAAC_CRATE}/Cargo.lock
            ${DEMO_DAAC_CRATE}/src/lib.rs
        WORKING_DIRECTORY ${DEMO_DAAC_CRATE}
        COMMENT "Building the locked Daachorse 5.1.0 C adapter"
        VERBATIM)
    add_custom_target(demo_daachorse_build DEPENDS ${DEMO_DAAC_STATIC})
    add_library(demo_daachorse STATIC IMPORTED GLOBAL)
    set_target_properties(demo_daachorse PROPERTIES IMPORTED_LOCATION ${DEMO_DAAC_STATIC})
    add_dependencies(demo_daachorse demo_daachorse_build)
    add_dependencies(demo_baseline_engine demo_daachorse_build)
    target_compile_definitions(demo_baseline_engine PRIVATE MS_DEMO_HAVE_DAACHORSE=1)
    target_link_libraries(demo_baseline_engine PUBLIC demo_daachorse ${CMAKE_DL_LIBS} m)
    foreach(_native_lib rt util)
        find_library(DEMO_DAAC_${_native_lib}_LIBRARY ${_native_lib})
        if(DEMO_DAAC_${_native_lib}_LIBRARY)
            target_link_libraries(demo_baseline_engine PUBLIC ${DEMO_DAAC_${_native_lib}_LIBRARY})
        endif()
    endforeach()
    set(BASELINE_DAACHORSE_ENABLED 1)
    set(BASELINE_DAACHORSE_VERSION "5.1.0")
endif()

file(WRITE ${CMAKE_BINARY_DIR}/benchmark-engines.env
    "BASELINE_DPDK_ENABLED=${BASELINE_DPDK_ENABLED}\n"
    "BASELINE_DPDK_VERSION=${BASELINE_DPDK_VERSION}\n"
    "BASELINE_DPDK_EXPECTED_VERSION=${MS_DPDK_EXPECTED_VERSION}\n"
    "BASELINE_DAACHORSE_ENABLED=${BASELINE_DAACHORSE_ENABLED}\n"
    "BASELINE_DAACHORSE_VERSION=${BASELINE_DAACHORSE_VERSION}\n"
    "BASELINE_BUILD_TYPE=${CMAKE_BUILD_TYPE}\n"
    "BASELINE_C_OPTIMIZATION=O2_NDEBUG\n"
    "BASELINE_RUST_PROFILE=release_O2_locked\n")

add_executable(bench_920hg 920hg/bench_920hg.c)
target_compile_features(bench_920hg PRIVATE c_std_11)
target_compile_options(bench_920hg PRIVATE -O2 -DNDEBUG -fno-profile-arcs -fno-test-coverage)
target_link_directories(bench_920hg PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../output/lib
    ${CMAKE_CURRENT_SOURCE_DIR}/../../output)
target_link_libraries(bench_920hg PRIVATE ms demo_baseline_engine Threads::Threads)
set_target_properties(bench_920hg PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
    BUILD_RPATH "$ORIGIN/../../output/lib;$ORIGIN/../lib")
get_target_property(_bench_link_options bench_920hg LINK_OPTIONS)
if(_bench_link_options)
    list(FILTER _bench_link_options EXCLUDE REGEX "^--coverage$")
    set_target_properties(bench_920hg PROPERTIES LINK_OPTIONS "${_bench_link_options}")
endif()
if(MS_ENABLE_PROFILING)
    target_compile_options(bench_920hg PRIVATE -g3 -fno-omit-frame-pointer)
    target_compile_options(demo_baseline_engine PRIVATE -g3 -fno-omit-frame-pointer)
endif()

add_executable(test_hash_optimized 920hg/test_hash_optimized.c)
target_compile_features(test_hash_optimized PRIVATE c_std_11)
target_include_directories(test_hash_optimized PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../ms/include)
target_link_libraries(test_hash_optimized PRIVATE ms Threads::Threads)
set_target_properties(test_hash_optimized PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

add_executable(test_hash_mutable 920hg/test_hash_mutable.c)
target_compile_features(test_hash_mutable PRIVATE c_std_11)
target_include_directories(test_hash_mutable PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../ms/include)
target_link_libraries(test_hash_mutable PRIVATE ms Threads::Threads)
set_target_properties(test_hash_mutable PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

add_executable(bench_hash_mutable 920hg/bench_hash_mutable.c)
target_compile_features(bench_hash_mutable PRIVATE c_std_11)
target_compile_options(bench_hash_mutable PRIVATE -O2 -DNDEBUG -Wall -Wextra)
# Allow LD_LIBRARY_PATH to select a retained libms for the same API benchmark.
# Some toolchains default to DT_RPATH, which would override that selection.
target_link_options(bench_hash_mutable PRIVATE -Wl,--enable-new-dtags)
target_link_libraries(bench_hash_mutable PRIVATE ms demo_baseline_engine Threads::Threads)
set_target_properties(bench_hash_mutable PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
if(MS_ENABLE_DPDK_BASELINE)
    target_compile_definitions(bench_hash_mutable PRIVATE MS_DEMO_HAVE_DPDK=1 ALLOW_EXPERIMENTAL_API)
    add_executable(test_dpdk_lf_qsbr 920hg/test_dpdk_lf_qsbr.c)
    target_compile_features(test_dpdk_lf_qsbr PRIVATE c_std_11)
    target_compile_definitions(test_dpdk_lf_qsbr PRIVATE ALLOW_EXPERIMENTAL_API)
    target_compile_options(test_dpdk_lf_qsbr PRIVATE -O2 -Wall -Wextra)
    target_link_libraries(test_dpdk_lf_qsbr PRIVATE demo_baseline_engine Threads::Threads)
    set_target_properties(test_dpdk_lf_qsbr PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
endif()

add_executable(test_baseline_engine test_baseline_engine.c)
target_compile_features(test_baseline_engine PRIVATE c_std_11)
target_compile_options(test_baseline_engine PRIVATE -Wall -Wextra)
target_link_libraries(test_baseline_engine PRIVATE demo_baseline_engine)
set_target_properties(test_baseline_engine PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# Keep these assertion-based unit regressions runnable without CUnit, DPDK or
# Rust. The optional adapter branches run against real engines when enabled.
add_custom_target(ms_regression_tests DEPENDS
    test_hash_optimized test_hash_mutable test_baseline_engine)
if(BUILD_TESTING)
    add_test(NAME hash_optimized COMMAND $<TARGET_FILE:test_hash_optimized>)
    add_test(NAME hash_mutable COMMAND $<TARGET_FILE:test_hash_mutable>)
    add_test(NAME baseline_adapter COMMAND $<TARGET_FILE:test_baseline_engine>)
    set_tests_properties(hash_optimized hash_mutable PROPERTIES
        LABELS "unit;hash" TIMEOUT 180)
    set_tests_properties(baseline_adapter PROPERTIES
        LABELS "unit;baseline" TIMEOUT 180)
    if(MS_ENABLE_DAACHORSE_BASELINE)
        add_test(NAME baseline_daachorse_rust
            COMMAND ${DEMO_CARGO_EXECUTABLE} test --release --locked --offline
                --manifest-path ${DEMO_DAAC_CRATE}/Cargo.toml
                --target-dir ${DEMO_DAAC_TARGET_DIR} --lib)
        set_tests_properties(baseline_daachorse_rust PROPERTIES
            LABELS "unit;baseline;daachorse" TIMEOUT 180
            WORKING_DIRECTORY ${DEMO_DAAC_CRATE})
    endif()
endif()

if(MS_DEMO_BENCHMARK_ONLY)
    return()
endif()

link_directories(
    ${CMAKE_CURRENT_SOURCE_DIR}/../../output/lib
    ${CMAKE_CURRENT_SOURCE_DIR}/../../output
)

add_executable(${target}
    api_demo.c
    demo_common.c
    flow_demo.c
    api_cli_demo.c
    api_catalog_demo.c
    api_session_demo.c
    api_session_extended_demo.c
    benchmark_runner.c
    data_generator_runner.c
    workflow_runner.cpp
    workflow_results.cpp
)

target_include_directories(${target}
    PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../ms/include
)

target_link_libraries(${target}
    PRIVATE
    ms
    demo_baseline_engine
    Threads::Threads
)

set_target_properties(${target}
    PROPERTIES
    BUILD_RPATH "$ORIGIN/../../../output/lib;$ORIGIN/../lib"
)
