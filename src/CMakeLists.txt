find_package(blake3 CONFIG REQUIRED)
find_package(liblzma CONFIG REQUIRED)
find_package(lz4 CONFIG REQUIRED)
find_package(xxHash CONFIG REQUIRED)
find_package(zstd CONFIG REQUIRED)
find_package(Threads REQUIRED)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

add_library(weld STATIC
	core/cpu.cpp
	core/error.cpp
	core/hash.cpp
	core/memory.cpp
	core/parallel.cpp
	core/varint.cpp
	core/version.cpp
	$<IF:$<PLATFORM_ID:Windows>,core/file_win.cpp,core/file_posix.cpp>
	format/codecs.cpp
	format/encoder.cpp
	format/format.cpp
	format/zstd_decoder.cpp
	match/blocks.cpp
	match/grams.cpp
	match/matcher.cpp
	match/quick.cpp
	match/samples.cpp
	match/suffix_array.cpp
	exe/elements.cpp
	exe/exe_image.cpp
	exe/exe_predict.cpp
	exe/exe_references.cpp
	exe/x86_decode.cpp
	engine/apply.cpp
	engine/diff.cpp
	engine/file.cpp
	engine/parallel_apply.cpp
	inplace/inplace.cpp
	transform/deflate.cpp
	transform/deflate_codes.cpp
	transform/deflate_recipe.cpp
	transform/deflate_trees.cpp
	transform/transform.cpp
	tree/manifest.cpp
	tree/tree.cpp)
add_library(weld::weld ALIAS weld)
target_include_directories(weld PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
if(WIN32 AND TARGET LZ4::lz4_shared)
	set_property(SOURCE format/codecs.cpp APPEND PROPERTY COMPILE_DEFINITIONS WELD_LZ4_DLL=1)
endif()
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|amd64|x86_64)$")
	set_property(SOURCE core/cpu.cpp match/samples.cpp APPEND PROPERTY COMPILE_DEFINITIONS WELD_CPU_X86_64=1)
	# MSVC emits BMI2 instructions only under /arch:AVX2, so its build of zstd also needs AVX2 and FMA. The second
	# build is the default wherever the CPU runs it: vcpkg's zstd checks for BMI2 with CPUID each time a stream
	# starts, which under a hypervisor costs about as much as applying a small patch.
	set_property(SOURCE format/zstd_decoder.cpp APPEND PROPERTY COMPILE_DEFINITIONS WELD_ZSTD_BMI2=1)
	if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
		set_property(SOURCE format/zstd_decoder.cpp APPEND PROPERTY COMPILE_DEFINITIONS WELD_ZSTD_BMI2_AVX2=1)
		set_property(SOURCE format/zstd_bmi2.cpp APPEND PROPERTY COMPILE_OPTIONS /arch:AVX2)
	else()
		set_property(SOURCE format/zstd_bmi2.cpp APPEND PROPERTY COMPILE_OPTIONS -mbmi -mbmi2 -mlzcnt
			$<IF:$<STREQUAL:${CMAKE_CXX_COMPILER_FRONTEND_VARIANT},MSVC>,/w,-w>)
	endif()
	set_source_files_properties(format/zstd_bmi2.cpp PROPERTIES SKIP_LINTING ON)
	# zstd_bmi2.cpp compiles zstd's own sources, so it builds in a target that stays out of the compile database.
	add_library(weld_zstd_bmi2 OBJECT format/zstd_bmi2.cpp)
	target_include_directories(weld_zstd_bmi2 PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}"
		"${PROJECT_SOURCE_DIR}/third_party/zstd")
	target_compile_features(weld_zstd_bmi2 PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,cxx_std_23,cxx_std_26>)
	target_compile_definitions(weld_zstd_bmi2 PRIVATE $<TARGET_PROPERTY:weld,COMPILE_DEFINITIONS>)
	target_link_libraries(weld_zstd_bmi2 PRIVATE zstd::libzstd)
	set_target_properties(weld_zstd_bmi2 PROPERTIES EXPORT_COMPILE_COMMANDS OFF CXX_SCAN_FOR_MODULES OFF)
	weld_target_defaults(weld_zstd_bmi2)
	target_sources(weld PRIVATE $<TARGET_OBJECTS:weld_zstd_bmi2>)
endif()
# WELD_VERSION_NUMBER gives the minor and patch numbers two digits each.
if(PROJECT_VERSION_MINOR GREATER 99 OR PROJECT_VERSION_PATCH GREATER 99)
	message(FATAL_ERROR "WELD_VERSION_NUMBER cannot hold version ${PROJECT_VERSION}")
endif()
configure_file("${PROJECT_SOURCE_DIR}/cmake/version.h.in" "${PROJECT_BINARY_DIR}/include/weld/version.h" @ONLY)
target_sources(weld PUBLIC FILE_SET HEADERS BASE_DIRS "${PROJECT_SOURCE_DIR}/include" "${PROJECT_BINARY_DIR}/include"
	FILES
	"${PROJECT_BINARY_DIR}/include/weld/version.h"
	"${PROJECT_SOURCE_DIR}/include/weld/c.h"
	"${PROJECT_SOURCE_DIR}/include/weld/config.hpp"
	"${PROJECT_SOURCE_DIR}/include/weld/error.hpp"
	"${PROJECT_SOURCE_DIR}/include/weld/file.hpp"
	"${PROJECT_SOURCE_DIR}/include/weld/io.hpp"
	"${PROJECT_SOURCE_DIR}/include/weld/patch.hpp"
	"${PROJECT_SOURCE_DIR}/include/weld/tree.hpp"
	"${PROJECT_SOURCE_DIR}/include/weld/version.hpp"
	"${PROJECT_SOURCE_DIR}/include/weld/weld.hpp")
target_compile_features(weld PUBLIC cxx_std_23 PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,cxx_std_23,cxx_std_26>)
target_compile_definitions(weld PRIVATE WELD_VERSION="${PROJECT_VERSION}" LZ4F_STATIC_LINKING_ONLY ZSTD_STATIC_LINKING_ONLY)
if(WIN32)
	target_compile_definitions(weld PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()
target_link_libraries(weld PRIVATE BLAKE3::blake3 liblzma::liblzma lz4::lz4 xxHash::xxhash zstd::libzstd
	Threads::Threads)
weld_target_defaults(weld)
if(WELD_IPO_ENABLED)
	set_property(TARGET weld PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
endif()

# The C interface, for linking statically.
add_library(weld_c STATIC capi/c_api.cpp)
add_library(weld::c ALIAS weld_c)
target_include_directories(weld_c PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(weld_c PUBLIC weld)
set_target_properties(weld_c PROPERTIES EXPORT_NAME c)
weld_target_defaults(weld_c)

# The C interface as a shared library that exports nothing else, for other languages to load.
if(WELD_BUILD_SHARED)
	# The shared library routes all allocations through its replacement operator new.
	set_property(SOURCE match/matcher.cpp APPEND PROPERTY COMPILE_DEFINITIONS WELD_SHARED_ALLOCATOR=1)
	set_target_properties(weld PROPERTIES POSITION_INDEPENDENT_CODE ON)
	if(TARGET weld_zstd_bmi2)
		set_target_properties(weld_zstd_bmi2 PROPERTIES POSITION_INDEPENDENT_CODE ON)
	endif()
	add_library(weld_shared SHARED capi/c_api.cpp)
	add_library(weld::shared ALIAS weld_shared)
	target_include_directories(weld_shared PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" PUBLIC
		"$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>" "$<BUILD_INTERFACE:${PROJECT_BINARY_DIR}/include>"
		"$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
	target_compile_definitions(weld_shared PRIVATE WELD_C_EXPORTS)
	target_link_libraries(weld_shared PRIVATE weld)
	set_target_properties(weld_shared PROPERTIES OUTPUT_NAME weld EXPORT_NAME shared CXX_VISIBILITY_PRESET hidden
		VISIBILITY_INLINES_HIDDEN ON VERSION "${PROJECT_VERSION}" SOVERSION "${PROJECT_VERSION_MAJOR}")
	if(WIN32)
		# weld-1.dll carries the major version, as libweld.so.1 and libweld.1.dylib do. The import library and the
		# debug information would otherwise take the static library's names.
		set_target_properties(weld_shared PROPERTIES RUNTIME_OUTPUT_NAME weld-1 ARCHIVE_OUTPUT_NAME weld_shared
			PDB_NAME weld_shared)
	else()
		# The functions weld/c.h declares, by name: a pattern would also catch the renamed zstd of the BMI2 build.
		set(header "${PROJECT_SOURCE_DIR}/include/weld/c.h")
		set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${header}")
		# A function after a line /* since 1.N */ goes in version node WELD_1.N, which a program built against it then
		# names; the others are in WELD_1.0.
		file(STRINGS "${header}" declarations REGEX "^WELD_C_API |^/[*] since 1[.][0-9]+ [*]/$")
		set(minors 0)
		set(functions_0 "")
		set(since 0)
		set(exported_list "")
		foreach(line IN LISTS declarations)
			if(line MATCHES "^/[*] since 1[.]([0-9]+) [*]/$")
				set(since "${CMAKE_MATCH_1}")
				list(APPEND minors "${since}")
			elseif(line MATCHES "(weld_[a-z_0-9]+)[(]")
				string(APPEND functions_${since} "\t\t${CMAKE_MATCH_1};\n")
				string(APPEND exported_list "_${CMAKE_MATCH_1}\n")
				set(since 0)
			endif()
		endforeach()
		list(REMOVE_DUPLICATES minors)
		list(SORT minors COMPARE NATURAL)
		set(version_script "")
		set(previous "")
		foreach(minor IN LISTS minors)
			string(APPEND version_script "WELD_1.${minor} {\n\tglobal:\n${functions_${minor}}")
			if(previous STREQUAL "")
				string(APPEND version_script "\tlocal:\n\t\t*;\n};\n")
			else()
				string(APPEND version_script "} ${previous};\n")
			endif()
			set(previous "WELD_1.${minor}")
		endforeach()
		if(APPLE)
			file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/weld_exports.txt" "${exported_list}")
			target_link_options(weld_shared PRIVATE
				"LINKER:-exported_symbols_list,${CMAKE_CURRENT_BINARY_DIR}/weld_exports.txt")
		else()
			file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/weld_exports.map" "${version_script}")
			target_link_options(weld_shared PRIVATE
				"LINKER:--version-script=${CMAKE_CURRENT_BINARY_DIR}/weld_exports.map")
			# The C++ runtime linked in needs no particular libstdc++ on the system, and its own allocations go
			# through the library's operator new, so the allocator weld_set_allocator names sees them too.
			if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
				target_link_options(weld_shared PRIVATE -static-libstdc++ -static-libgcc)
			endif()
		endif()
	endif()
	weld_target_defaults(weld_shared)
endif()

if(WELD_BUILD_MODULE)
	add_library(weld_module STATIC)
	add_library(weld::module ALIAS weld_module)
	target_sources(weld_module PUBLIC FILE_SET CXX_MODULES FILES weld.cppm)
	set_source_files_properties(weld.cppm PROPERTIES SKIP_LINTING ON)
	target_link_libraries(weld_module PUBLIC weld)
	set_target_properties(weld_module PROPERTIES EXPORT_NAME module)
	weld_target_defaults(weld_module)
endif()

foreach(target IN ITEMS weld weld_c weld_shared weld_module)
	if(NOT TARGET ${target})
		continue()
	endif()
	if(WELD_IMPORT_STD)
		target_compile_definitions(${target} PRIVATE WELD_IMPORT_STD=1)
	elseif(NOT target STREQUAL "weld_module")
		set_target_properties(${target} PROPERTIES CXX_SCAN_FOR_MODULES OFF)
	endif()
endforeach()

set(config_dir "${CMAKE_INSTALL_LIBDIR}/cmake/weld")
install(TARGETS weld EXPORT weld-targets
	ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
	FILE_SET HEADERS DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
install(TARGETS weld_c EXPORT weld-targets ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}")
if(WELD_BUILD_SHARED)
	install(TARGETS weld_shared EXPORT weld-targets
		RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
		LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
		ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}")
endif()
set(module_export "")
if(WELD_BUILD_MODULE)
	install(TARGETS weld_module EXPORT weld-targets
		ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
		FILE_SET CXX_MODULES DESTINATION "${CMAKE_INSTALL_DATADIR}/weld/modules")
	set(module_export CXX_MODULES_DIRECTORY cxx-modules)
endif()
install(EXPORT weld-targets NAMESPACE weld:: DESTINATION "${config_dir}" ${module_export})
configure_package_config_file("${PROJECT_SOURCE_DIR}/cmake/weld-config.cmake.in"
	"${PROJECT_BINARY_DIR}/weld-config.cmake" INSTALL_DESTINATION "${config_dir}")
write_basic_package_version_file("${PROJECT_BINARY_DIR}/weld-config-version.cmake" COMPATIBILITY SameMajorVersion)
install(FILES "${PROJECT_BINARY_DIR}/weld-config.cmake" "${PROJECT_BINARY_DIR}/weld-config-version.cmake"
	DESTINATION "${config_dir}")
