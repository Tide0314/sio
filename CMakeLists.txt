cmake_minimum_required(VERSION 3.20)
project(sio VERSION 0.6.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(SIO_BUILD_EXAMPLES "Build SIO example applications" ON)
option(SIO_BUILD_TESTS "Build SIO unit tests" ON)
option(SIO_BUILD_FUZZERS "Build libFuzzer harnesses (Clang only)" OFF)
option(SIO_BUILD_BENCHMARKS "Build SIO microbenchmarks" OFF)

if(SIO_BUILD_FUZZERS)
    if(NOT CMAKE_C_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "SIO_BUILD_FUZZERS requires Clang (libFuzzer)")
    endif()
    if(SIO_BUILD_TESTS OR SIO_BUILD_EXAMPLES)
        message(FATAL_ERROR "SIO_BUILD_FUZZERS requires -DSIO_BUILD_TESTS=OFF -DSIO_BUILD_EXAMPLES=OFF")
    endif()
endif()

include(CTest)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

find_package(Threads REQUIRED)

add_library(sio_cjson STATIC
    third_party/cjson/cJSON.c
)
target_include_directories(sio_cjson
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/third_party/cjson>
)

add_library(sio STATIC
    src/value.c
    src/snapshot.c
    src/input.c
    src/output.c
    src/config.c
    src/engine.c
    src/static_world.c
)

add_library(sio::sio ALIAS sio)

target_include_directories(sio
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)

target_link_libraries(sio
    PUBLIC
        Threads::Threads
    PRIVATE
        sio_cjson
        m
)

if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(sio PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()

# Durability/WAL is an adapter layer: applications that do not need crash
# recovery link only sio::sio; persistence users additionally link sio::persist.
add_library(sio_persist STATIC
    src/persist.c
)
add_library(sio::persist ALIAS sio_persist)
set_target_properties(sio_persist PROPERTIES EXPORT_NAME persist)
target_include_directories(sio_persist PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(sio_persist
    PUBLIC
        sio::sio
    PRIVATE
        sio_cjson
)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(sio_persist PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()

install(TARGETS sio sio_persist sio_cjson
    EXPORT sioTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
)

install(DIRECTORY include/sio
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)

install(EXPORT sioTargets
    FILE sioTargets.cmake
    NAMESPACE sio::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/sio
)

configure_package_config_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/sioConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/sioConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/sio
)

write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/sioConfigVersion.cmake
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)

install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/sioConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/sioConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/sio
)

if(SIO_BUILD_EXAMPLES)
    add_executable(sio_smart_light
        examples/smart_light/smart_light_world.c
        examples/smart_light/main.c
    )
    target_link_libraries(sio_smart_light PRIVATE sio::sio)
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(sio_smart_light PRIVATE -Wall -Wextra -Wpedantic -Werror)
    endif()

    add_executable(sio_multi_world_timer
        examples/multi_world_timer/main.c
    )
    target_link_libraries(sio_multi_world_timer PRIVATE sio::sio)
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(sio_multi_world_timer PRIVATE -Wall -Wextra -Wpedantic -Werror)
    endif()

    add_executable(sio_epoll_gateway
        examples/epoll_gateway/main.c
    )
    target_link_libraries(sio_epoll_gateway PRIVATE sio::sio)
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(sio_epoll_gateway PRIVATE -Wall -Wextra -Wpedantic -Werror)
    endif()
endif()

if(BUILD_TESTING AND SIO_BUILD_TESTS)
    add_executable(sio_tests
        tests/test_sio.c
        examples/smart_light/smart_light_world.c
    )
    target_link_libraries(sio_tests PRIVATE sio::sio sio::persist)
    target_include_directories(sio_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/examples/smart_light)
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(sio_tests PRIVATE -Wall -Wextra -Wpedantic -Werror)
    endif()

    foreach(test_case
        snapshot_immutability
        state_evolution
        dependency_propagation
        cycle_rejection
        atomic_commit
        conflict_detection
        dynamic_configuration
        snapshot_serialization
        deterministic_replay
        output_generation
        failure_feedback
        sink_reentrancy_guard
        rule_callback_reentrancy
        strict_config_validation
        concurrent_evolution
        static_world_zero_malloc
        persistence_checkpoint_wal
        callback_lifecycle
        value_roundtrip_exact
        map_alias_safety
        same_rule_overwrite_conflict
        persistence_resume_and_rotation
        durable_world_facade
        config_validation_hardening
        static_world_hardening
        property_roundtrip
        concurrent_sink_lifecycle
    )
        add_test(NAME sio.${test_case} COMMAND sio_tests --case=${test_case})
        set_tests_properties(sio.${test_case} PROPERTIES TIMEOUT 30)
    endforeach()
endif()

if(SIO_BUILD_FUZZERS)
    target_compile_options(sio PRIVATE -fsanitize=fuzzer-no-link,address,undefined -fno-omit-frame-pointer)
    target_compile_options(sio_persist PRIVATE -fsanitize=fuzzer-no-link,address,undefined -fno-omit-frame-pointer)
    target_compile_options(sio_cjson PRIVATE -fsanitize=fuzzer-no-link,address,undefined -fno-omit-frame-pointer)
    add_executable(sio_fuzz_serialization fuzz/fuzz_serialization.c)
    target_link_libraries(sio_fuzz_serialization PRIVATE sio::sio sio::persist)
    target_compile_options(sio_fuzz_serialization PRIVATE -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer)
    target_link_options(sio_fuzz_serialization PRIVATE -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer)
endif()

if(SIO_BUILD_BENCHMARKS)
    add_executable(sio_bench bench/bench_sio.c)
    target_link_libraries(sio_bench PRIVATE sio::sio)
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(sio_bench PRIVATE -Wall -Wextra -Wpedantic -Werror)
    endif()
endif()
