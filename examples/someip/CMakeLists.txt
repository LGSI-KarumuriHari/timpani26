# SPDX-FileCopyrightText: Copyright 2026 LG Electronics Inc.
# SPDX-License-Identifier: MIT

cmake_minimum_required(VERSION 3.10)
project(vsomeip_examples C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Include directories
include_directories(
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../../sample-apps/src
)

# TIMPANI L1 (TT) wrapper of the example
add_library(timpani_rt SHARED
    src/libtimpani_rt.cpp
    ../../sample-apps/src/libttsched.c
)

# Event (L2) connection library (feature 008), built from the sample-apps
# source so that the example needs no installed copy.
add_library(timpani_evt_static STATIC
    ../../sample-apps/src/libtimpani_evt.c
)
set_target_properties(timpani_evt_static PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
)
target_compile_options(timpani_evt_static PRIVATE -Wall -Wextra -Werror)
target_link_libraries(timpani_evt_static PRIVATE pthread)

# Add subdirectories
add_subdirectory(radar_based_fcw)
