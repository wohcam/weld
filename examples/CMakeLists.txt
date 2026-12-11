# The tests build the examples and run each on the committed test data.
add_executable(weld_example_stream_apply stream_apply.cpp)
add_executable(weld_example_update_folder update_folder.cpp)
foreach(example IN ITEMS weld_example_stream_apply weld_example_update_folder)
	target_link_libraries(${example} PRIVATE weld::weld)
	set_target_properties(${example} PROPERTIES CXX_SCAN_FOR_MODULES OFF)
	weld_target_defaults(${example})
endforeach()

set(data "${PROJECT_SOURCE_DIR}/tests/data")
set(work "${CMAKE_CURRENT_BINARY_DIR}/work")
add_test(NAME example_stream_apply COMMAND weld_example_stream_apply "${data}/text.old" "${data}/text.weld"
	"${CMAKE_CURRENT_BINARY_DIR}/text.new")
add_test(NAME example_update_folder COMMAND "${CMAKE_COMMAND}" "-DEXAMPLE=$<TARGET_FILE:weld_example_update_folder>"
	"-DDATA=${data}" "-DWORK=${work}" -P "${CMAKE_CURRENT_SOURCE_DIR}/run_update_folder.cmake")

if(WELD_BUILD_SHARED AND NOT (WELD_SANITIZERS OR WELD_FUZZ OR WELD_COVERAGE))
	add_executable(weld_example_allocator allocator.c)
	target_link_libraries(weld_example_allocator PRIVATE weld::shared)
	set_target_properties(weld_example_allocator PROPERTIES LINKER_LANGUAGE CXX)
	add_test(NAME example_allocator COMMAND weld_example_allocator)
	set_tests_properties(example_allocator PROPERTIES ENVIRONMENT_MODIFICATION
		"PATH=path_list_prepend:$<TARGET_FILE_DIR:weld_shared>;LD_LIBRARY_PATH=path_list_prepend:$<TARGET_FILE_DIR:weld_shared>")
endif()
