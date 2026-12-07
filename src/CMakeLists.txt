find_package(blake3 CONFIG REQUIRED)
find_package(liblzma CONFIG REQUIRED)
find_package(lz4 CONFIG REQUIRED)
find_package(xxHash CONFIG REQUIRED)
find_package(ZLIB REQUIRED)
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
	format/encoder.cpp
	format/format.cpp
	format/zstd_decoder.cpp
	match/blocks.cpp
	match/matcher.cpp
	match/suffix_array.cpp
	exe/exe_image.cpp
	exe/exe_predict.cpp
	exe/exe_references.cpp
	exe/x86_decode.cpp
	engine/apply.cpp
	engine/diff.cpp
	engine/file.cpp)
add_library(weld::weld ALIAS weld)
target_include_directories(weld PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
set_property(SOURCE core/hash.cpp APPEND PROPERTY COMPILE_DEFINITIONS XXH_INLINE_ALL)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|x86_64)$")
	target_sources(weld PRIVATE core/hash_avx2.cpp)
	set_property(SOURCE core/cpu.cpp APPEND PROPERTY COMPILE_DEFINITIONS WELD_CPU_X86_64=1)
	set_property(SOURCE core/hash.cpp APPEND PROPERTY COMPILE_DEFINITIONS WELD_HASH_AVX2=1)
	set_property(SOURCE core/hash_avx2.cpp APPEND PROPERTY COMPILE_DEFINITIONS XXH_INLINE_ALL)
	set_property(SOURCE core/hash_avx2.cpp APPEND PROPERTY COMPILE_OPTIONS
		$<IF:$<STREQUAL:${CMAKE_CXX_COMPILER_FRONTEND_VARIANT},MSVC>,/arch:AVX2,-mavx2>)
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
target_sources(weld PUBLIC FILE_SET HEADERS BASE_DIRS "${PROJECT_SOURCE_DIR}/include" FILES
	"${PROJECT_SOURCE_DIR}/include/weld/config.hpp"
	"${PROJECT_SOURCE_DIR}/include/weld/error.hpp"
	"${PROJECT_SOURCE_DIR}/include/weld/file.hpp"
	"${PROJECT_SOURCE_DIR}/include/weld/io.hpp"
	"${PROJECT_SOURCE_DIR}/include/weld/patch.hpp"
	"${PROJECT_SOURCE_DIR}/include/weld/version.hpp"
	"${PROJECT_SOURCE_DIR}/include/weld/weld.hpp")
target_compile_features(weld PUBLIC cxx_std_23 PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,cxx_std_23,cxx_std_26>)
target_compile_definitions(weld PRIVATE WELD_VERSION="${PROJECT_VERSION}" XXH_STATIC_LINKING_ONLY ZSTD_STATIC_LINKING_ONLY)
if(WIN32)
	target_compile_definitions(weld PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()
target_link_libraries(weld PRIVATE BLAKE3::blake3 liblzma::liblzma lz4::lz4 xxHash::xxhash ZLIB::ZLIB zstd::libzstd
	Threads::Threads)
weld_target_defaults(weld)
if(WELD_IPO_ENABLED)
	set_property(TARGET weld PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
	if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|x86_64)$")
		# Keep AVX2 codegen isolated to hash_avx2.cpp so LTO cannot hoist AVX2 instructions into baseline code.
		set_property(SOURCE core/hash_avx2.cpp APPEND PROPERTY COMPILE_OPTIONS
			$<IF:$<CXX_COMPILER_ID:MSVC>,/GL-,-fno-lto>)
	endif()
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

foreach(target IN ITEMS weld weld_module)
	if(NOT TARGET ${target})
		continue()
	endif()
	if(WELD_IMPORT_STD)
		target_compile_definitions(${target} PRIVATE WELD_IMPORT_STD=1)
	elseif(target STREQUAL "weld")
		set_target_properties(${target} PROPERTIES CXX_SCAN_FOR_MODULES OFF)
	endif()
endforeach()

set(config_dir "${CMAKE_INSTALL_LIBDIR}/cmake/weld")
install(TARGETS weld EXPORT weld-targets
	ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
	FILE_SET HEADERS DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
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
