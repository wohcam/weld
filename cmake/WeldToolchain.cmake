include_guard(GLOBAL)

option(WELD_CLANG_TIDY "Run clang-tidy on weld's sources" OFF)
option(WELD_HARDENED_STDLIB "Turn on the standard library's precondition checks" OFF)
set(WELD_SANITIZERS "" CACHE STRING "Sanitizers to build with: address, undefined")
option(WELD_FUZZ "Instrument for libFuzzer" OFF)
option(WELD_COVERAGE "Build with Clang source-based coverage" OFF)

set(weld_clang_cl OFF)
if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
	set(weld_clang_cl ON)
endif()

set(weld_module_supported OFF)
if(CMAKE_GENERATOR MATCHES "^Ninja"
		AND ((CMAKE_CXX_COMPILER_ID STREQUAL "MSVC" AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 19.51)
			OR (CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 22)
			OR (CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 16)))
	set(weld_module_supported ON)
endif()
# clang-tidy rejects the std BMI built for clang-cl, and the MSVC STL's std module ignores _DISABLE_STL_ANNOTATION.
set(weld_import_std_supported OFF)
if(weld_module_supported AND CMAKE_VERSION VERSION_GREATER_EQUAL 4.5
		AND NOT (MSVC AND (WELD_SANITIZERS OR WELD_FUZZ)) AND NOT (weld_clang_cl AND WELD_CLANG_TIDY))
	set(weld_import_std_supported ON)
endif()

option(WELD_BUILD_MODULE "Build the weld module (Ninja generators only)" ${weld_module_supported})
option(WELD_IMPORT_STD "Reach the standard library through import std (CMake 4.5 and Ninja)" ${weld_import_std_supported})
if(WELD_BUILD_MODULE AND NOT weld_module_supported)
	message(FATAL_ERROR "WELD_BUILD_MODULE needs a Ninja generator and MSVC 19.51, Clang 22 or GCC 16")
endif()
if(WELD_IMPORT_STD AND NOT weld_import_std_supported)
	message(FATAL_ERROR "WELD_IMPORT_STD needs CMake 4.5 and the conditions of WELD_BUILD_MODULE, and does not work"
		" with the MSVC STL together with sanitizers or fuzzing, or with clang-cl together with clang-tidy")
endif()

if(WELD_CLANG_TIDY)
	get_filename_component(weld_compiler_dir "${CMAKE_CXX_COMPILER}" DIRECTORY)
	find_program(WELD_CLANG_TIDY_EXE NAMES clang-tidy HINTS "${weld_compiler_dir}" REQUIRED)
endif()
if((WELD_SANITIZERS OR WELD_FUZZ) AND weld_clang_cl)
	execute_process(COMMAND "${CMAKE_CXX_COMPILER}" /clang:-print-runtime-dir OUTPUT_VARIABLE WELD_CLANG_RUNTIME_DIR
		OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
	cmake_path(CONVERT "${WELD_CLANG_RUNTIME_DIR}" TO_CMAKE_PATH_LIST WELD_CLANG_RUNTIME_DIR)
endif()
if(WELD_COVERAGE AND NOT (CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "GNU"))
	message(FATAL_ERROR "WELD_COVERAGE needs Clang")
endif()
if(WELD_FUZZ AND NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
	message(FATAL_ERROR "WELD_FUZZ needs Clang or clang-cl")
endif()
