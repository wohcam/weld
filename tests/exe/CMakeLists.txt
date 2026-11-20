set(exe_tools decode_check exe_cost exe_predict refs_count)
# exe_patch replaces the global allocation functions to count what apply allocates, which sanitizer runtimes also
# replace.
if(NOT (WELD_SANITIZERS OR WELD_FUZZ))
	list(APPEND exe_tools exe_patch)
endif()
foreach(tool IN LISTS exe_tools)
	add_executable(weld_${tool} ${tool}.cpp)
	target_include_directories(weld_${tool} PRIVATE "${PROJECT_SOURCE_DIR}/src")
	target_link_libraries(weld_${tool} PRIVATE weld::weld)
	set_target_properties(weld_${tool} PROPERTIES CXX_SCAN_FOR_MODULES OFF)
	weld_target_defaults(weld_${tool})
endforeach()
