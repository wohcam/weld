cmake_minimum_required(VERSION 4.4)

project(weld VERSION 0.0.0 DESCRIPTION "Binary diff and patch library with its own patch format" LANGUAGES CXX)

list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")
include(WeldToolchain)
include(WeldWarnings)

option(WELD_BUILD_TESTS "Build the tests" ${PROJECT_IS_TOP_LEVEL})
option(WELD_BUILD_TOOL "Build the weld command-line tool" ${PROJECT_IS_TOP_LEVEL})

add_subdirectory(src)
if(WELD_BUILD_TOOL OR WELD_BUILD_TESTS)
	add_subdirectory(tools/weld)
endif()

if(WELD_BUILD_TESTS)
	enable_testing()
	add_subdirectory(tests)
endif()
