find_package(GTest CONFIG REQUIRED)
find_package(lz4 CONFIG REQUIRED)
find_package(zstd CONFIG REQUIRED)
find_package(ZLIB REQUIRED)
include(GoogleTest)

set(weld_test_properties "")
if(WELD_SANITIZERS MATCHES "address" OR WELD_FUZZ)
	set(weld_test_properties ENVIRONMENT "ASAN_OPTIONS=allocator_may_return_null=1")
elseif(WELD_SANITIZERS MATCHES "thread")
	set(weld_test_properties ENVIRONMENT "TSAN_OPTIONS=halt_on_error=1 allocator_may_return_null=1")
endif()
if(WELD_COVERAGE)
	find_program(WELD_LLVM_PROFDATA NAMES llvm-profdata REQUIRED)
	find_program(WELD_LLVM_COV NAMES llvm-cov REQUIRED)
	set(profiles "${PROJECT_BINARY_DIR}/coverage")
	set(weld_test_properties ENVIRONMENT "LLVM_PROFILE_FILE=${profiles}/%p.profraw" FIXTURES_REQUIRED weld_coverage)
endif()

add_test(NAME layout_checks COMMAND "${CMAKE_COMMAND}" "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}"
	-P "${CMAKE_CURRENT_SOURCE_DIR}/check_layout.cmake")

add_subdirectory(unit)
add_subdirectory(exe)
add_subdirectory(capi)
add_test(NAME tool COMMAND "${CMAKE_COMMAND}" "-DWELD=$<TARGET_FILE:weld_tool>" "-DVERSION=${PROJECT_VERSION}" "-DDATA=${CMAKE_CURRENT_SOURCE_DIR}/data"
	"-DCORPUS=${CMAKE_CURRENT_SOURCE_DIR}/fuzz/corpus" "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/tool" -P
	"${CMAKE_CURRENT_SOURCE_DIR}/tool/run.cmake")
if(weld_test_properties)
	set_tests_properties(tool PROPERTIES ${weld_test_properties})
endif()
if(WELD_FUZZ)
	add_subdirectory(fuzz)
endif()

if(WELD_COVERAGE)
	add_test(NAME coverage_clean COMMAND "${CMAKE_COMMAND}" -E rm -rf "${profiles}")
	set_tests_properties(coverage_clean PROPERTIES FIXTURES_SETUP weld_coverage)
	add_test(NAME coverage_report COMMAND "${CMAKE_COMMAND}"
		"-DPROFDATA=${WELD_LLVM_PROFDATA}" "-DLLVM_COV=${WELD_LLVM_COV}" "-DPROFILES=${profiles}"
		"-DSOURCES=${PROJECT_SOURCE_DIR}/src"
		"-DBINARIES=$<TARGET_FILE:weld_unit_tests>|$<TARGET_FILE:weld_memory_tests>|$<TARGET_FILE:weld_tool>"
		-P "${PROJECT_SOURCE_DIR}/cmake/WeldCoverage.cmake")
	set_tests_properties(coverage_report PROPERTIES FIXTURES_CLEANUP weld_coverage)
endif()

if(NOT (WELD_SANITIZERS OR WELD_FUZZ OR WELD_COVERAGE))
	set(consumer_dir "${PROJECT_BINARY_DIR}/consumer")
	set(consumer_prefix_path "${consumer_dir}/prefix" ${CMAKE_PREFIX_PATH})
	if(DEFINED VCPKG_INSTALLED_DIR)
		list(APPEND consumer_prefix_path "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}")
	endif()
	list(JOIN consumer_prefix_path "|" consumer_prefix_path)
	set(consumer_script "${CMAKE_CURRENT_SOURCE_DIR}/consumer/run.cmake")
	add_test(NAME consumer_install COMMAND "${CMAKE_COMMAND}" "-DINSTALL_FROM=${PROJECT_BINARY_DIR}"
		"-DPREFIX=${consumer_dir}/prefix" "-DBUILD_TYPE=$<CONFIG>" -P "${consumer_script}")
	set_tests_properties(consumer_install PROPERTIES FIXTURES_SETUP weld_consumer LABELS consumer)
	include(GNUInstallDirs)
	add_test(NAME consumer_layout COMMAND "${CMAKE_COMMAND}" "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}"
		"-DINSTALLED_INCLUDE=${consumer_dir}/prefix/${CMAKE_INSTALL_INCLUDEDIR}"
		-P "${CMAKE_CURRENT_SOURCE_DIR}/check_layout.cmake")
	set_tests_properties(consumer_layout PROPERTIES FIXTURES_REQUIRED weld_consumer LABELS consumer)
	add_test(NAME consumer_cli COMMAND "${CMAKE_COMMAND}"
		"-DWELD=${consumer_dir}/prefix/${CMAKE_INSTALL_BINDIR}/weld${CMAKE_EXECUTABLE_SUFFIX}"
		"-DVERSION=${PROJECT_VERSION}" "-DDATA=${CMAKE_CURRENT_SOURCE_DIR}/data"
		"-DCORPUS=${CMAKE_CURRENT_SOURCE_DIR}/fuzz/corpus" "-DWORK=${consumer_dir}/cli"
		-P "${CMAKE_CURRENT_SOURCE_DIR}/tool/run.cmake")
	set_tests_properties(consumer_cli PROPERTIES FIXTURES_REQUIRED weld_consumer LABELS consumer)

	set(consumer_programs consumer_cli)
	set(consumers header_ninja header_subdirectory header_fetchcontent)
	if(WELD_BUILD_MODULE)
		list(APPEND consumers module_ninja)
	endif()
	if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
		list(APPEND consumers header_vs)
	endif()
	foreach(consumer IN LISTS consumers)
		set(generator Ninja)
		if(consumer STREQUAL "header_vs")
			set(generator "Visual Studio 18 2026")
		endif()
		set(module OFF)
		if(consumer STREQUAL "module_ninja")
			set(module ON)
		endif()
		set(from package)
		if(consumer MATCHES "^header_(subdirectory|fetchcontent)$")
			set(from ${CMAKE_MATCH_1})
		endif()
		add_test(NAME consumer_${consumer} COMMAND "${CMAKE_COMMAND}" "-DPREFIX_PATH=${consumer_prefix_path}"
			"-DBINARY=${consumer_dir}/${consumer}" "-DGENERATOR=${generator}" "-DCOMPILER=${CMAKE_CXX_COMPILER}"
			"-DBUILD_TYPE=$<CONFIG>" "-DMSVC_RUNTIME=${CMAKE_MSVC_RUNTIME_LIBRARY}" "-DMODULE=${module}"
			"-DCTEST=${CMAKE_CTEST_COMMAND}" "-DPLATFORM=${CMAKE_CXX_COMPILER_ARCHITECTURE_ID}"
			"-DCXX_FLAGS=${CMAKE_CXX_FLAGS}" "-DFROM=${from}" "-DSOURCE=${PROJECT_SOURCE_DIR}"
			"-DLAUNCHER=${CMAKE_CXX_COMPILER_LAUNCHER}" -P "${consumer_script}")
		set_tests_properties(consumer_${consumer} PROPERTIES FIXTURES_REQUIRED weld_consumer LABELS consumer)
		list(APPEND consumer_programs consumer_${consumer})
	endforeach()
	if(WIN32)
		# The dependencies' DLLs, if they are DLLs, are beside the build's tool.
		set_tests_properties(${consumer_programs} PROPERTIES
			ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:weld_tool>")
	endif()
endif()
