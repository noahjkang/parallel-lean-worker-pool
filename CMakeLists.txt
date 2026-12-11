cmake_minimum_required(VERSION 3.22)
project(parallel_lean_worker_pool VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

option(LEAN_POOL_BUILD_TESTS "Build unit and integration tests" ON)
option(LEAN_POOL_BUILD_BENCHMARKS "Build C++ microbenchmarks" ON)
option(LEAN_POOL_BUILD_PYTHON "Build nanobind Python module" OFF)
option(LEAN_POOL_ENABLE_ASAN "Enable AddressSanitizer and UBSan" OFF)
option(LEAN_POOL_ENABLE_TSAN "Enable ThreadSanitizer" OFF)

if(NOT UNIX)
    message(FATAL_ERROR "parallel-lean-worker-pool targets Linux / WSL2 (epoll, posix_spawn, timerfd, cgroups v2).")
endif()

include(FetchContent)

# simdjson (zero-copy JSON parsing without exceptions on hot path)
FetchContent_Declare(
    simdjson
    GIT_REPOSITORY https://github.com/simdjson/simdjson.git
    GIT_TAG        v3.10.1
    GIT_SHALLOW    TRUE
)
set(SIMDJSON_EXCEPTIONS OFF CACHE BOOL "" FORCE)
set(SIMDJSON_ENABLE_THREADS ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(simdjson)

FetchContent_Declare(
    xxhash
    GIT_REPOSITORY https://github.com/Cyan4973/xxHash.git
    GIT_TAG        v0.8.2
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  cmake_unofficial
)
set(XXHASH_BUILD_XXHSUM OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(xxhash)

add_library(lean_pool_core STATIC
    src/canonicalizer.cpp
    src/cgroup.cpp
    src/framing.cpp
    src/header_cache.cpp
    src/proof_dag.cpp
    src/replay_log.cpp
    src/uds_server.cpp
    src/worker_slot.cpp
    src/reactor.cpp
    src/daemon.cpp
)

target_include_directories(lean_pool_core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

target_link_libraries(lean_pool_core
    PUBLIC
        simdjson::simdjson
        xxHash::xxhash
        pthread
)

target_compile_options(lean_pool_core PRIVATE
    -Wall -Wextra -Wpedantic
    -Wno-missing-field-initializers
)

if(LEAN_POOL_ENABLE_ASAN)
    target_compile_options(lean_pool_core PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(lean_pool_core PUBLIC -fsanitize=address,undefined)
elseif(LEAN_POOL_ENABLE_TSAN)
    target_compile_options(lean_pool_core PUBLIC -fsanitize=thread -fno-omit-frame-pointer)
    target_link_options(lean_pool_core PUBLIC -fsanitize=thread)
endif()

add_executable(lean_pool_cli src/main.cpp)
target_link_libraries(lean_pool_cli PRIVATE lean_pool_core)

if(LEAN_POOL_BUILD_TESTS)
    enable_testing()

    add_executable(mock_repl tests/mock_repl.cpp)
    target_compile_options(mock_repl PRIVATE -Wall -Wextra -Wpedantic)

    add_executable(test_framing tests/test_framing.cpp)
    target_link_libraries(test_framing PRIVATE lean_pool_core)
    add_test(NAME test_framing COMMAND test_framing)

    add_executable(test_cgroup tests/test_cgroup.cpp)
    target_link_libraries(test_cgroup PRIVATE lean_pool_core)
    add_test(NAME test_cgroup COMMAND test_cgroup)

    add_executable(test_canonicalizer_dag tests/test_canonicalizer_dag.cpp)
    target_link_libraries(test_canonicalizer_dag PRIVATE lean_pool_core)
    add_test(NAME test_canonicalizer_dag COMMAND test_canonicalizer_dag)

    add_executable(test_header_replay tests/test_header_replay.cpp)
    target_link_libraries(test_header_replay PRIVATE lean_pool_core)
    target_compile_definitions(test_header_replay PRIVATE
        MOCK_REPL_PATH="$<TARGET_FILE:mock_repl>"
    )
    add_test(NAME test_header_replay COMMAND test_header_replay)

    add_executable(test_reactor tests/test_reactor.cpp)
    target_link_libraries(test_reactor PRIVATE lean_pool_core)
    target_compile_definitions(test_reactor PRIVATE
        MOCK_REPL_PATH="$<TARGET_FILE:mock_repl>"
    )
    add_test(NAME test_reactor COMMAND test_reactor)
    add_executable(test_uds_server tests/test_uds_server.cpp)
    target_link_libraries(test_uds_server PRIVATE lean_pool_core)
    target_compile_definitions(test_uds_server PRIVATE
        MOCK_REPL_PATH="$<TARGET_FILE:mock_repl>"
    )
    add_test(NAME test_uds_server COMMAND test_uds_server)
endif()

if(LEAN_POOL_BUILD_BENCHMARKS)
    add_executable(bench_canonicalizer_dag benchmarks/bench_canonicalizer_dag.cpp)
    target_link_libraries(bench_canonicalizer_dag PRIVATE lean_pool_core)
endif()

if(LEAN_POOL_BUILD_PYTHON)
    find_package(Python 3.10 COMPONENTS Interpreter Development.Module REQUIRED)
    FetchContent_Declare(
        nanobind
        GIT_REPOSITORY https://github.com/wjakob/nanobind.git
        GIT_TAG        v2.4.0
        GIT_SHALLOW    TRUE
    )
    FetchContent_MakeAvailable(nanobind)

    nanobind_add_module(_lean_pool_ext python/bindings.cpp)
    target_link_libraries(_lean_pool_ext PRIVATE lean_pool_core)
    install(TARGETS _lean_pool_ext LIBRARY DESTINATION lean_pool)
endif()
