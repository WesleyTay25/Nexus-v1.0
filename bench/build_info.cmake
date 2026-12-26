# Runs on every build and writes down which commit is being built, so each result can be traced back to its code
# Only touches the file when something changed, otherwise every build would recompile the benchmark
execute_process(COMMAND git rev-parse --short HEAD WORKING_DIRECTORY "${SOURCE_DIR}"
    OUTPUT_VARIABLE COMMIT OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
execute_process(COMMAND git status --porcelain WORKING_DIRECTORY "${SOURCE_DIR}"
    OUTPUT_VARIABLE CHANGES OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
if(NOT COMMIT)
    set(COMMIT "unknown")
endif()
if(CHANGES OR COMMIT STREQUAL "unknown")
    set(DIRTY "true")
else()
    set(DIRTY "false")
endif()

file(CONFIGURE OUTPUT "${OUTPUT}" @ONLY CONTENT [[
#pragma once
#define NEXUS_COMMIT "@COMMIT@"
#define NEXUS_DIRTY @DIRTY@
#define NEXUS_FLAGS "@FLAGS@"
#define NEXUS_SOURCE_DIR "@SOURCE_DIR@"
]])
