# Runs each language binding's tests against weld_shared, for the toolchains this system has. Each test is labelled
# "bindings"; the languages without a toolchain are listed at configure time.
if(NOT TARGET weld_shared)
	message(FATAL_ERROR "WELD_TEST_BINDINGS needs WELD_BUILD_SHARED")
endif()

set(library "$<TARGET_FILE:weld_shared>")
set(library_dir "$<TARGET_FILE_DIR:weld_shared>")
if(WIN32)
	set(search "PATH=path_list_prepend:${library_dir}")
elseif(APPLE)
	set(search "DYLD_LIBRARY_PATH=path_list_prepend:${library_dir}")
else()
	set(search "LD_LIBRARY_PATH=path_list_prepend:${library_dir}")
endif()
set(missing "")
# cgo and SwiftPM do not track weld/c.h, which lies outside their packages; a define of its hash makes them rebuild
# their C parts when it changes.
set(header "${PROJECT_SOURCE_DIR}/include/weld/c.h")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${header}")
file(SHA256 "${header}" header_hash)
set(header_define "-DWELD_C_H_SHA256=${header_hash}")

function(weld_binding_test name)
	cmake_parse_arguments(PARSE_ARGV 1 arg "" "WORKING_DIRECTORY" "COMMAND;ENVIRONMENT")
	if(NOT arg_WORKING_DIRECTORY)
		set(arg_WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
	endif()
	add_test(NAME binding_${name} COMMAND ${arg_COMMAND} WORKING_DIRECTORY "${arg_WORKING_DIRECTORY}")
	set_tests_properties(binding_${name} PROPERTIES LABELS bindings ENVIRONMENT "${arg_ENVIRONMENT}"
		ENVIRONMENT_MODIFICATION "${search}")
endfunction()

find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
	weld_binding_test(python COMMAND Python3::Interpreter -m unittest discover -v -s
		"${CMAKE_CURRENT_SOURCE_DIR}/python/tests"
		ENVIRONMENT "WELD_LIBRARY=${library}" "PYTHONPATH=${CMAKE_CURRENT_SOURCE_DIR}/python/src")
else()
	list(APPEND missing Python)
endif()

find_program(WELD_CARGO cargo)
if(WELD_CARGO)
	weld_binding_test(rust COMMAND "${WELD_CARGO}" test --manifest-path "${CMAKE_CURRENT_SOURCE_DIR}/rust/Cargo.toml"
		ENVIRONMENT "WELD_LIB_DIR=$<TARGET_LINKER_FILE_DIR:weld_shared>"
		"CARGO_TARGET_DIR=${CMAKE_CURRENT_BINARY_DIR}/rust")
else()
	list(APPEND missing Rust)
endif()

find_program(WELD_DOTNET dotnet)
if(WELD_DOTNET)
	weld_binding_test(csharp COMMAND "${WELD_DOTNET}" test
		"${CMAKE_CURRENT_SOURCE_DIR}/csharp/Weld.Tests/Weld.Tests.csproj" --artifacts-path
		"${CMAKE_CURRENT_BINARY_DIR}/csharp" ENVIRONMENT "WELD_LIBRARY=${library}" "DOTNET_CLI_TELEMETRY_OPTOUT=1")
else()
	list(APPEND missing "C#")
endif()

# cgo needs a C compiler of the GNU kind, which MSVC builds do not have.
find_program(WELD_GO go)
if(WELD_GO AND NOT MSVC)
	weld_binding_test(go COMMAND "${WELD_GO}" test -count=1 ./... WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/go"
		ENVIRONMENT "CGO_CFLAGS=-I${PROJECT_BINARY_DIR}/include ${header_define}" "CGO_LDFLAGS=-L${library_dir}"
		"GOFLAGS=-modcacherw")
else()
	list(APPEND missing Go)
endif()

find_package(Java COMPONENTS Development)
find_package(JNI COMPONENTS JVM)
if(Java_FOUND AND JNI_FOUND)
	include(UseJava)
	add_library(weld_jni MODULE java/src/main/c/weld_jni.c)
	target_include_directories(weld_jni PRIVATE ${JNI_INCLUDE_DIRS})
	target_link_libraries(weld_jni PRIVATE weld_shared)
	add_jar(weld_java SOURCES java/src/main/java/weld/Weld.java java/src/test/java/weld/WeldTest.java
		OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/java")
	get_target_property(jar weld_java JAR_FILE)
	weld_binding_test(java COMMAND "${Java_JAVA_EXECUTABLE}" -cp "${jar}" weld.WeldTest
		ENVIRONMENT "WELD_JNI_LIBRARY=$<TARGET_FILE:weld_jni>")
else()
	list(APPEND missing Java)
endif()

find_program(WELD_NODE node)
# Node-API is the same in every Node version's headers, so any node-gyp has fetched will do.
file(GLOB node_gyp_headers LIST_DIRECTORIES true "$ENV{LOCALAPPDATA}/node-gyp/Cache/*/include/node"
	"$ENV{HOME}/.cache/node-gyp/*/include/node" "$ENV{HOME}/Library/Caches/node-gyp/*/include/node")
find_path(WELD_NODE_API node_api.h PATH_SUFFIXES node include/node HINTS ${node_gyp_headers})
if(WELD_NODE AND WELD_NODE_API)
	add_library(weld_node MODULE js/src/weld_node.c)
	target_include_directories(weld_node PRIVATE "${WELD_NODE_API}")
	target_link_libraries(weld_node PRIVATE weld_shared)
	if(WIN32)
		# node.exe exports Node-API itself: an import library of the functions the addon calls, made here, stands in
		# for the node.lib that node-gyp would download.
		set(node_lib "${CMAKE_CURRENT_BINARY_DIR}/node.lib")
		set(node_def "${CMAKE_CURRENT_SOURCE_DIR}/js/node.def")
		set(machine "$<IF:$<STREQUAL:${CMAKE_SYSTEM_PROCESSOR},ARM64>,ARM64,X64>")
		add_custom_command(OUTPUT "${node_lib}" COMMAND "${CMAKE_AR}" /nologo "/def:${node_def}" "/out:${node_lib}"
			"/machine:${machine}" DEPENDS "${node_def}" VERBATIM)
		add_custom_target(weld_node_import DEPENDS "${node_lib}")
		add_dependencies(weld_node weld_node_import)
		target_link_libraries(weld_node PRIVATE "${node_lib}")
	elseif(APPLE)
		# The functions come from the node executable that loads the addon.
		target_link_options(weld_node PRIVATE "LINKER:-undefined,dynamic_lookup")
	endif()
	set_target_properties(weld_node PROPERTIES PREFIX "" SUFFIX ".node" OUTPUT_NAME weld)
	weld_binding_test(js COMMAND "${WELD_NODE}" --test "${CMAKE_CURRENT_SOURCE_DIR}/js/test/weld.test.js"
		ENVIRONMENT "WELD_NODE_ADDON=$<TARGET_FILE:weld_node>")
else()
	list(APPEND missing JavaScript)
endif()

find_program(WELD_SWIFT swift)
if(WELD_SWIFT AND NOT WIN32)
	weld_binding_test(swift COMMAND "${WELD_SWIFT}" test --package-path "${CMAKE_CURRENT_SOURCE_DIR}/swift"
		--scratch-path "${CMAKE_CURRENT_BINARY_DIR}/swift" -Xcc "-I${PROJECT_SOURCE_DIR}/include" -Xcc
		"-I${PROJECT_BINARY_DIR}/include" -Xcc "${header_define}" -Xlinker
		"-L${library_dir}")
else()
	list(APPEND missing Swift)
endif()

if(missing)
	list(JOIN missing ", " missing)
	message(STATUS "Binding tests left out for want of a toolchain: ${missing}")
endif()
