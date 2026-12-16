cmake_minimum_required(VERSION 4.5)
project(weld_consumer LANGUAGES CXX)

option(WELD_CONSUMER_MODULE "Consume weld through import weld" OFF)
find_package(weld 1.0 CONFIG REQUIRED)

enable_testing()
if(WELD_CONSUMER_MODULE)
	add_executable(weld_consumer module_main.cpp)
	target_link_libraries(weld_consumer PRIVATE weld::module)
	if(CMAKE_CXX_STDLIB_MODULES_JSON)
		add_executable(weld_consumer_import_std module_main.cpp)
		target_compile_definitions(weld_consumer_import_std PRIVATE WELD_CONSUMER_IMPORT_STD=1)
		target_link_libraries(weld_consumer_import_std PRIVATE weld::module)
		add_test(NAME weld_consumer_import_std COMMAND weld_consumer_import_std)
	endif()
else()
	set(header_check_sources "")
	foreach(header IN ITEMS c.h config.hpp error.hpp file.hpp io.hpp patch.hpp tree.hpp version.h version.hpp weld.hpp)
		string(REPLACE "." "_" stem "${header}")
		set(tu "${CMAKE_CURRENT_BINARY_DIR}/header_check_${stem}.cpp")
		file(WRITE "${tu}" "#include <weld/${header}>\n")
		list(APPEND header_check_sources "${tu}")
	endforeach()
	add_library(weld_header_checks OBJECT ${header_check_sources})
	target_link_libraries(weld_header_checks PRIVATE weld::weld)
	# An imported target's include folders are system folders, whose warnings compilers hide; a project that builds
	# weld as a subproject sees them, so they are checked here with every warning on.
	set_target_properties(weld_header_checks PROPERTIES CXX_SCAN_FOR_MODULES OFF NO_SYSTEM_FROM_IMPORTED ON
		COMPILE_WARNING_AS_ERROR ON)
	if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
		target_compile_options(weld_header_checks PRIVATE /W4 /permissive-)
	elseif(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
		target_compile_options(weld_header_checks PRIVATE -Weverything -Wno-c++98-compat -Wno-c++98-compat-pedantic
			-Wno-padded)
	elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
		target_compile_options(weld_header_checks PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion
			-Wshadow -Wold-style-cast -Wuseless-cast -Wcast-qual -Wcast-align -Wundef -Wdouble-promotion
			-Wnull-dereference -Wformat=2 -Wnon-virtual-dtor -Woverloaded-virtual -Wduplicated-cond -Wlogical-op
			-Wredundant-decls -Wmissing-declarations -Wsuggest-override -Wzero-as-null-pointer-constant -Wextra-semi)
	endif()

	add_executable(weld_consumer header_main.cpp)
	target_link_libraries(weld_consumer PRIVATE weld::weld)
	add_dependencies(weld_consumer weld_header_checks)
	set_target_properties(weld_consumer PROPERTIES CXX_SCAN_FOR_MODULES OFF)
endif()
add_test(NAME weld_consumer COMMAND weld_consumer)
