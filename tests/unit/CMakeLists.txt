add_executable(weld_unit_tests apply_test.cpp blocks_test.cpp c_api_test.cpp data_test.cpp deflate_test.cpp elements_test.cpp
	encoder_test.cpp exe_apply_test.cpp exe_cases_test.cpp exe_image_test.cpp exe_predict_test.cpp file_test.cpp grams_test.cpp hash_test.cpp inplace_test.cpp instructions_test.cpp
	matcher_test.cpp parallel_test.cpp progress_test.cpp roundtrip_test.cpp
	smoke_test.cpp suffix_array_test.cpp transform_test.cpp tree_test.cpp wasm_test.cpp x86_decode_test.cpp zstd_decoder_test.cpp)
set_property(SOURCE zstd_decoder_test.cpp APPEND PROPERTY COMPILE_DEFINITIONS _CRT_SECURE_NO_WARNINGS
	ZSTD_STATIC_LINKING_ONLY)
set_property(SOURCE encoder_test.cpp exe_apply_test.cpp tree_test.cpp APPEND PROPERTY COMPILE_DEFINITIONS
	ZSTD_STATIC_LINKING_ONLY)
set_property(SOURCE file_test.cpp APPEND PROPERTY COMPILE_DEFINITIONS _CRT_SECURE_NO_WARNINGS)
# zlib's stream then takes its input as const.
set_property(SOURCE deflate_test.cpp transform_test.cpp APPEND PROPERTY COMPILE_DEFINITIONS ZLIB_CONST)
target_include_directories(weld_unit_tests PRIVATE "${PROJECT_SOURCE_DIR}/src")
# On MSVC the gmock and gtest DLLs each hold a copy of GoogleTest, so GTest::gtest_main would find none of the tests.
target_link_libraries(weld_unit_tests PRIVATE weld::weld weld::c lz4::lz4 zstd::libzstd ZLIB::ZLIB GTest::gmock_main)
target_compile_definitions(weld_unit_tests PRIVATE WELD_TEST_VERSION="${PROJECT_VERSION}"
	WELD_TEST_DATA_DIR="${PROJECT_SOURCE_DIR}/tests/data" WELD_TEST_EXE_DIR="${PROJECT_SOURCE_DIR}/tests/fuzz/corpus")
set_target_properties(weld_unit_tests PROPERTIES CXX_SCAN_FOR_MODULES OFF)
weld_target_defaults(weld_unit_tests)
gtest_discover_tests(weld_unit_tests DISCOVERY_MODE PRE_TEST PROPERTIES ${weld_test_properties})

add_executable(weld_fixture_writer fixture_writer.cpp)
target_compile_definitions(weld_fixture_writer PRIVATE WELD_TEST_DATA_DIR="${PROJECT_SOURCE_DIR}/tests/data")
target_include_directories(weld_fixture_writer PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(weld_fixture_writer PRIVATE weld::weld)
set_target_properties(weld_fixture_writer PROPERTIES CXX_SCAN_FOR_MODULES OFF)
weld_target_defaults(weld_fixture_writer)
add_test(NAME writer_determinism COMMAND "${CMAKE_COMMAND}" "-DWRITER=$<TARGET_FILE:weld_fixture_writer>"
	"-DWORK=${CMAKE_CURRENT_BINARY_DIR}/writer-samples" -P "${CMAKE_CURRENT_SOURCE_DIR}/check_writer.cmake")
if(weld_test_properties)
	set_tests_properties(writer_determinism PROPERTIES ${weld_test_properties})
endif()
# The tests that apply patches, again through the build of zstd's decoder that this system does not pick by default.
set(other_zstd portable)
if(NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|amd64|x86_64)$")
	set(other_zstd bmi2)
endif()
gtest_discover_tests(weld_unit_tests DISCOVERY_MODE PRE_TEST TEST_SUFFIX ".other_zstd"
	TEST_FILTER "Apply*:ExeApply.*:RoundTrip.*:*DataPairs.*:Files.*:ZstdDecoder.*"
	PROPERTIES ${weld_test_properties} ENVIRONMENT_MODIFICATION "WELD_TEST_ZSTD_BUILD=set:${other_zstd}")

# Replaces the global allocation functions to count what apply allocates, which sanitizer runtimes also replace. A
# GoogleTest DLL would keep its own, and free with one what the other allocated.
get_target_property(gtest_type GTest::gtest TYPE)
if(NOT (WELD_SANITIZERS OR WELD_FUZZ OR (WIN32 AND gtest_type STREQUAL "SHARED_LIBRARY")))
	add_executable(weld_memory_tests memory_test.cpp)
	target_include_directories(weld_memory_tests PRIVATE "${PROJECT_SOURCE_DIR}/src")
	target_link_libraries(weld_memory_tests PRIVATE weld::weld GTest::gtest_main)
	target_compile_definitions(weld_memory_tests PRIVATE WELD_TEST_EXE_DIR="${PROJECT_SOURCE_DIR}/tests/fuzz/corpus")
	set_target_properties(weld_memory_tests PROPERTIES CXX_SCAN_FOR_MODULES OFF)
	weld_target_defaults(weld_memory_tests)
	gtest_discover_tests(weld_memory_tests DISCOVERY_MODE PRE_TEST PROPERTIES ${weld_test_properties})
endif()

# Wraps system calls of the library's file layer to make them fail, which needs the GNU linkers' --wrap.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
	add_executable(weld_fault_tests fault_test.cpp)
	target_link_libraries(weld_fault_tests PRIVATE weld::weld GTest::gtest_main)
	target_link_options(weld_fault_tests PRIVATE "LINKER:--wrap=close,--wrap=fsync,--wrap=fstat,--wrap=mmap")
	set_target_properties(weld_fault_tests PROPERTIES CXX_SCAN_FOR_MODULES OFF)
	weld_target_defaults(weld_fault_tests)
	gtest_discover_tests(weld_fault_tests DISCOVERY_MODE PRE_TEST PROPERTIES ${weld_test_properties})
endif()

if(WELD_BUILD_MODULE)
	add_executable(weld_module_smoke module_smoke.cpp)
	target_link_libraries(weld_module_smoke PRIVATE weld::module)
	target_compile_definitions(weld_module_smoke PRIVATE WELD_TEST_VERSION="${PROJECT_VERSION}")
	set_source_files_properties(module_smoke.cpp PROPERTIES SKIP_LINTING ON)
	weld_target_defaults(weld_module_smoke)
	add_test(NAME module_smoke COMMAND weld_module_smoke)
	if(weld_test_properties)
		set_tests_properties(module_smoke PROPERTIES ${weld_test_properties})
	endif()
endif()
