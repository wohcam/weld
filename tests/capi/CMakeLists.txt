# The C interface compiled as strict C99 (MSVC's oldest C is C11) and run, against the static library and, when it is
# built, the shared one, whose exports must be the C interface's functions and nothing else. Sanitizer and coverage
# builds test the C interface through the unit tests instead.
if(WELD_SANITIZERS OR WELD_FUZZ OR WELD_COVERAGE)
	return()
endif()

function(weld_c_test target library)
	add_executable(${target} c99_test.c)
	target_link_libraries(${target} PRIVATE ${library})
	target_compile_definitions(${target} PRIVATE WELD_TEST_VERSION="${PROJECT_VERSION}")
	if(CMAKE_C_COMPILER_ID STREQUAL "MSVC")
		target_compile_options(${target} PRIVATE /std:c11 /W4 /WX)
	elseif(CMAKE_C_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
		target_compile_options(${target} PRIVATE /W4 /WX /clang:-std=c99 /clang:-pedantic /clang:-Wextra)
	else()
		target_compile_options(${target} PRIVATE -std=c99 -Wall -Wextra -Werror -pedantic)
	endif()
	set_target_properties(${target} PROPERTIES LINKER_LANGUAGE CXX)
	add_test(NAME ${target} COMMAND ${target})
endfunction()

weld_c_test(weld_c99_static weld::c)
if(WELD_BUILD_SHARED)
	weld_c_test(weld_c99_shared weld::shared)
	target_compile_definitions(weld_c99_shared PRIVATE WELD_TEST_SHARED=1)
	set_tests_properties(weld_c99_shared PROPERTIES
		ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:weld_shared>")
	if(WIN32)
		find_program(WELD_DUMPBIN dumpbin REQUIRED)
		set(lister "${WELD_DUMPBIN}")
	else()
		set(lister "${CMAKE_NM}")
	endif()
	add_test(NAME weld_shared_exports COMMAND "${CMAKE_COMMAND}" "-DLIBRARY=$<TARGET_FILE:weld_shared>"
		"-DLISTER=${lister}" "-DHEADER=${PROJECT_SOURCE_DIR}/include/weld/c.h" -P
		"${CMAKE_CURRENT_SOURCE_DIR}/check_exports.cmake")
endif()
# On glibc, a program can count every malloc of the process: with an allocator set, the shared library makes none.
if(WELD_BUILD_SHARED AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
	add_executable(weld_shared_heap heap_test.c)
	target_link_libraries(weld_shared_heap PRIVATE weld::shared)
	target_compile_options(weld_shared_heap PRIVATE -std=c11 -Wall -Wextra -Werror)
	set_target_properties(weld_shared_heap PROPERTIES LINKER_LANGUAGE CXX)
	add_test(NAME weld_shared_heap COMMAND weld_shared_heap)
	set_tests_properties(weld_shared_heap PROPERTIES SKIP_RETURN_CODE 77
		ENVIRONMENT_MODIFICATION "LD_LIBRARY_PATH=path_list_prepend:$<TARGET_FILE_DIR:weld_shared>")
endif()
