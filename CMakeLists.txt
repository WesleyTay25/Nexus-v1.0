cmake_minimum_required(VERSION 3.24)

project(Nexus LANGUAGES CXX)

include(FetchContent) # dependencies is fetched during compile time instead of fetching during runtime to reduce latency

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON) # ensure that compilation fails loudly when c++ 20 isnt avail
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON) # creates a json file that lets the IDE know that C++ 20 is being used

# UNCOMMENT IF ADDING DEPENDENCIES
# list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
# include(Dependencies) 

add_library(Nexus_project INTERFACE) # project only contains one c++ file and many header files, interface gives a shared settings config to all files

target_include_directories(
    Nexus_project
    INTERFACE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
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

set_target_properties(
    Nexus
    PROPERTIES
        OUTPUT_NAME "Nexus"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/src"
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

set_target_properties(
    terminal
    PROPERTIES
        OUTPUT_NAME "terminal"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tools"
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

set_target_properties(
    liquidity
    PROPERTIES
        OUTPUT_NAME "liquidity"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tools"
)

## include benchmark tools if uw here
# cmake doesnt compile the code -> just a translator for a different tool to do the building work