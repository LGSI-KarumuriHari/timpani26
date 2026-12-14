cmake_minimum_required(VERSION 3.6)
## SPDX header
# SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
# SPDX-License-Identifier: MIT

cmake_minimum_required(VERSION 3.6)

# Read version from VERSION file
# Try local VERSION first (for container builds), then parent directory
if(EXISTS "${CMAKE_SOURCE_DIR}/VERSION")
    file(READ "${CMAKE_SOURCE_DIR}/VERSION" VERSION_CONTENT)
elseif(EXISTS "${CMAKE_SOURCE_DIR}/../VERSION")
    file(READ "${CMAKE_SOURCE_DIR}/../VERSION" VERSION_CONTENT)
else()
    set(VERSION_CONTENT "0.0.0-dev")
    message(WARNING "VERSION file not found, using default: ${VERSION_CONTENT}")
endif()
string(STRIP "${VERSION_CONTENT}" PROJECT_VERSION_STRING)

# project name and version
project(sample_apps VERSION ${PROJECT_VERSION_STRING} DESCRIPTION "Timpani Sample Apps")

# Get Git commit hash for version tracking
# First check if passed via -DGIT_COMMIT_HASH (for container builds)
if(NOT DEFINED GIT_COMMIT_HASH OR GIT_COMMIT_HASH STREQUAL "unknown")
    execute_process(
        COMMAND git rev-parse --short HEAD
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        OUTPUT_VARIABLE GIT_COMMIT_HASH
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
endif()
if(NOT GIT_COMMIT_HASH)
    set(GIT_COMMIT_HASH "unknown")
endif()

# Get build timestamp
string(TIMESTAMP BUILD_TIMESTAMP "%Y-%m-%d %H:%M:%S UTC" UTC)

# Generate version header with actual source info
configure_file(
    ${CMAKE_SOURCE_DIR}/src/version.h.in
    ${CMAKE_BINARY_DIR}/version.h
    @ONLY
)
include_directories(${CMAKE_BINARY_DIR})

# library install config
install(TARGETS
	ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
	LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
	PUBLIC_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)

# sample_apps program
add_library(ttsched SHARED src/libttsched.c)
target_include_directories(ttsched PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(ttsched PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
)
target_compile_options(ttsched PRIVATE -Wall -Wextra -Werror)

# Event (L2) connection library, feature 008: own object /timpani_evt.
# timpani_evt.h is its public header; timpani_evt_shm*.h stay internal.
add_library(timpani_evt SHARED src/libtimpani_evt.c)
target_include_directories(timpani_evt PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
set_target_properties(timpani_evt PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    PUBLIC_HEADER src/timpani_evt.h
)
target_compile_options(timpani_evt PRIVATE -Wall -Wextra -Werror)
target_link_libraries(timpani_evt PRIVATE pthread)

add_executable(sample_apps src/sample_apps.c)
target_include_directories(sample_apps
			PUBLIC ${CMAKE_SOURCE_DIR}/src
            PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_compile_options(sample_apps
		PUBLIC ${LIBSYSTEMD_CFLAGS_OTHER}
)
target_link_libraries(sample_apps PUBLIC m ttsched)

add_executable(cbstask src/cbstask.c)

# Event (L2) test app for target verification, feature 008 P1.
add_executable(evttask src/evttask.c)
set_target_properties(evttask PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(evttask PRIVATE -Wall -Wextra -Werror)
target_link_libraries(evttask PRIVATE timpani_evt pthread)

# Data-Driven (feature 009) target verification app. The implementation lives
# in libttsched beside the existing 011 mapping; 008 remains a separate target.
add_executable(datatask src/datatask.c)
set_target_properties(datatask PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(datatask PRIVATE -Wall -Wextra -Werror)
target_link_libraries(datatask PRIVATE ttsched pthread)

option(BUILD_TESTS "Build sample-app host tests" OFF)
if(BUILD_TESTS)
    enable_testing()
    add_executable(test_timpani_data
        tests/test_timpani_data.c
        src/libttsched.c
        src/libtimpani_evt.c
    )
    set_target_properties(test_timpani_data PROPERTIES
        C_STANDARD 11
        C_STANDARD_REQUIRED ON
    )
    target_include_directories(test_timpani_data PRIVATE src)
    target_compile_options(test_timpani_data PRIVATE -Wall -Wextra -Werror)
    target_compile_definitions(test_timpani_data PRIVATE
        TIMPANI_TTSCHED_SHM_NAME="/timpani_ttsched_test"
        TIMPANI_DATA_NAME="/timpani_data_test"
        TIMPANI_EVT_SHM_PATH="/timpani_evt_test"
        TIMPANI_TEST_HOOKS=1
    )
    target_link_libraries(test_timpani_data PRIVATE pthread)
    add_test(NAME sample-apps-data-protocol COMMAND test_timpani_data)

    add_executable(test_datatask_payload tests/test_datatask_payload.c)
    set_target_properties(test_datatask_payload PROPERTIES
        C_STANDARD 11
        C_STANDARD_REQUIRED ON
    )
    target_include_directories(test_datatask_payload PRIVATE src)
    target_compile_options(test_datatask_payload PRIVATE -Wall -Wextra -Werror)
    target_link_libraries(test_datatask_payload PRIVATE ttsched pthread)
    add_test(NAME sample-apps-payload-protocol COMMAND test_datatask_payload)
endif()
