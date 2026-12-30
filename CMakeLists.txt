cmake_minimum_required(VERSION 3.24)

project(Nexus LANGUAGES CXX)

# an unset build type means no optimisation at all, which would ruin every benchmark
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

include(FetchContent) # dependencies is fetched during compile time instead of fetching during runtime to reduce latency

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON) # ensure that compilation fails loudly when c++ 20 isnt avail
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON) # creates a json file that lets the IDE know that C++ 20 is being used
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}") # every program ends up directly in the build folder

option(NEXUS_BUILD_TESTS "Build unit tests (downloads GoogleTest)" ON)
option(NEXUS_NATIVE "Optimise for this machine's CPU" ON)
set(NEXUS_SANITIZE "" CACHE STRING "address;undefined or thread")

find_package(Threads REQUIRED) # the SPSC queue test runs two threads

# UNCOMMENT IF ADDING DEPENDENCIES
# list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
# include(Dependencies) 

add_library(Nexus_project INTERFACE) # project only contains one c++ file and many header files, interface gives a shared settings config to all files

target_include_directories(
    Nexus_project
    INTERFACE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${CMAKE_CURRENT_SOURCE_DIR}" # so tests can include "support/..."
) # source path for include headers

target_compile_features(Nexus_project INTERFACE cxx_std_20)

target_compile_options(
    Nexus_project
    INTERFACE
        -Wall
        -Wextra
        -Wpedantic
        -fno-exceptions
) # adding compilations warnings, exceptions take a lot of time (contains many unwanted instructions which compete agaisnt hot path instructions in instuction cache)

target_link_libraries(Nexus_project INTERFACE Threads::Threads)

# let the compiler use every instruction this CPU has (the flag has a different name on ARM and x86)
if(NEXUS_NATIVE)
    include(CheckCXXCompilerFlag)
    check_cxx_compiler_flag(-march=native HAS_MARCH_NATIVE)
    check_cxx_compiler_flag(-mcpu=native HAS_MCPU_NATIVE)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64" AND HAS_MCPU_NATIVE)
        set(NEXUS_CPU_FLAG -mcpu=native)
    elseif(HAS_MARCH_NATIVE)
        set(NEXUS_CPU_FLAG -march=native)
    endif()
    target_compile_options(Nexus_project INTERFACE ${NEXUS_CPU_FLAG})
endif()
string(TOUPPER "${CMAKE_BUILD_TYPE}" NEXUS_BUILD_TYPE_UPPER) # CMake keeps the flags of each build type in CMAKE_CXX_FLAGS_RELEASE and so on

# sanitizers must be on for everything that gets linked together, including GoogleTest
if(NEXUS_SANITIZE)
    string(REPLACE ";" "," SANITIZE_LIST "${NEXUS_SANITIZE}")
    add_compile_options(-fsanitize=${SANITIZE_LIST} -fno-omit-frame-pointer)
    add_link_options(-fsanitize=${SANITIZE_LIST})
endif()

## MAIN ENGINE

add_executable(
    Nexus
    src/Nexus_main.cpp # only this file will be executable
)

target_link_libraries(
    Nexus
    PRIVATE
        Nexus_project   
)

## TERMINAL FOR UI

add_executable(
    terminal
    tools/terminal.cpp 
)

target_link_libraries(
    terminal
    PRIVATE
        Nexus_project  # link library to this project
)

## SIMULATE LIQUIDITY

add_executable(
    liquidity
    tools/liquidity.cpp 
)

target_link_libraries(
    liquidity
    PRIVATE
        Nexus_project  # link library to this project
)

## TESTS

if(NEXUS_BUILD_TESTS)
    FetchContent_Declare(
        googletest
        GIT_REPOSITORY https://github.com/google/googletest.git
        GIT_TAG v1.15.2
        GIT_SHALLOW TRUE
    )
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googletest)

    enable_testing()
    include(GoogleTest)

    add_executable(
        unit_tests
        tests/core_test.cpp
        tests/order_book_test.cpp
        tests/engine_test.cpp
        tests/fuzz_test.cpp
        tests/bench_test.cpp
        tests/pipeline_test.cpp
        tests/full_pipeline_test.cpp
        tests/pipeline_bench_test.cpp
    )
    target_link_libraries(unit_tests PRIVATE Nexus_project GTest::gtest_main)
    gtest_discover_tests(unit_tests) # ctest runs each test in its own process, so one crash doesn't hide the rest

    # separate program because it replaces the global operator new. Sanitizers replace it too, so the two can't be combined
    if(NOT NEXUS_SANITIZE)
        add_executable(allocation_test tests/allocation_test.cpp)
        target_link_libraries(allocation_test PRIVATE Nexus_project GTest::gtest_main)
        gtest_discover_tests(allocation_test)
    endif()
endif()

## BENCHMARK

# writes build/generated/build_info.h with the current commit, checked again on every build
add_custom_target(
    build_info
    COMMAND ${CMAKE_COMMAND}
        "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
        "-DOUTPUT=${CMAKE_BINARY_DIR}/generated/build_info.h"
        "-DFLAGS=${CMAKE_BUILD_TYPE} ${CMAKE_CXX_FLAGS_${NEXUS_BUILD_TYPE_UPPER}} ${NEXUS_CPU_FLAG}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/bench/build_info.cmake"
    BYPRODUCTS "${CMAKE_BINARY_DIR}/generated/build_info.h"
    VERBATIM
)

add_executable(bench bench/bench_main.cpp)
add_dependencies(bench build_info) # the header must exist before bench is compiled
target_include_directories(bench PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(bench PRIVATE Nexus_project)

# the same for the multi-worker pipeline
add_executable(pipeline_bench bench/pipeline_bench.cpp)
add_dependencies(pipeline_bench build_info)
target_include_directories(pipeline_bench PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(pipeline_bench PRIVATE Nexus_project)

# cmake doesnt compile the code -> just a translator for a different tool to do the building work