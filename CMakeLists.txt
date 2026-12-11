cmake_minimum_required(VERSION 4.5)

project(weld VERSION 1.0.0 DESCRIPTION "Binary diff and patch library with its own patch format" LANGUAGES CXX)

list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")
include(WeldToolchain)
include(WeldWarnings)

option(WELD_BUILD_TESTS "Build the tests" ${PROJECT_IS_TOP_LEVEL})
option(WELD_BUILD_TOOL "Build the weld command-line tool" ${PROJECT_IS_TOP_LEVEL})
option(WELD_TEST_BINDINGS "Test the language bindings through ctest, with the toolchains found" OFF)

if(WELD_BUILD_TESTS OR WELD_TEST_BINDINGS)
	# The C interface's tests and the bindings' native parts compile C.
	enable_language(C)
endif()
add_subdirectory(src)
if(WELD_BUILD_TOOL OR WELD_BUILD_TESTS)
	add_subdirectory(tools/weld)
endif()

if(WELD_BUILD_TESTS)
	enable_testing()
	add_subdirectory(tests)
	add_subdirectory(examples)
endif()
if(WELD_TEST_BINDINGS)
	enable_testing()
	add_subdirectory(bindings)
endif()
