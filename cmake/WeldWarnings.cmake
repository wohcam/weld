include_guard(GLOBAL)

function(weld_target_defaults target)
	set_target_properties(${target} PROPERTIES CXX_EXTENSIONS OFF COMPILE_WARNING_AS_ERROR ON)
	if(CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
		target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8)
		if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
			# C4324 reports the padding an alignas member asks for; whether a struct needs it depends on the sizes of
			# the target's other members, so ARM64 builds hit it where x64 builds do not.
			target_compile_options(${target} PRIVATE /Zc:__cplusplus /Zc:preprocessor /wd4324)
		else()
			target_compile_options(${target} PRIVATE -Wconversion -Wsign-conversion -Wshadow
				-Wno-unused-command-line-argument)
		endif()
	else()
		target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow)
	endif()

	if(WELD_HARDENED_STDLIB)
		target_compile_definitions(${target} PRIVATE $<IF:$<BOOL:${MSVC}>,_MSVC_STL_HARDENING=1,_GLIBCXX_ASSERTIONS>)
	endif()

	set(sanitize ${WELD_SANITIZERS})
	if(WELD_FUZZ)
		list(APPEND sanitize fuzzer-no-link)
	endif()
	if(sanitize)
		list(JOIN sanitize "," sanitize)
		if(MSVC)
			# vcpkg's GoogleTest is built without ASan; mismatched STL container annotations fail the link.
			target_compile_definitions(${target} PRIVATE _DISABLE_STL_ANNOTATION)
		endif()
		if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
			target_compile_options(${target} PRIVATE /fsanitize=${sanitize})
			target_link_options(${target} PRIVATE /INFERASANLIBS /INCREMENTAL:NO)
			set_target_properties(${target} PROPERTIES MSVC_RUNTIME_CHECKS "")
		elseif(CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
			target_compile_options(${target} PRIVATE -fsanitize=${sanitize})
			set_target_properties(${target} PROPERTIES MSVC_RUNTIME_CHECKS "")
			set(crt dynamic)
			if(CMAKE_MSVC_RUNTIME_LIBRARY AND NOT CMAKE_MSVC_RUNTIME_LIBRARY MATCHES "DLL")
				set(crt static)
			endif()
			target_link_options(${target} PRIVATE "${WELD_CLANG_RUNTIME_DIR}/clang_rt.asan_dynamic-x86_64.lib"
				"/WHOLEARCHIVE:${WELD_CLANG_RUNTIME_DIR}/clang_rt.asan_${crt}_runtime_thunk-x86_64.lib")
			get_target_property(type ${target} TYPE)
			if(type STREQUAL "EXECUTABLE")
				# MSVC's own ASan runtime has the same file name and is on PATH in a developer shell.
				add_custom_command(TARGET ${target} POST_BUILD COMMAND "${CMAKE_COMMAND}" -E copy_if_different
					"${WELD_CLANG_RUNTIME_DIR}/clang_rt.asan_dynamic-x86_64.dll" "$<TARGET_FILE_DIR:${target}>")
			endif()
		else()
			target_compile_options(${target} PRIVATE -fsanitize=${sanitize} -fno-sanitize-recover=all
				-fno-omit-frame-pointer)
			target_link_options(${target} PRIVATE -fsanitize=${sanitize})
		endif()
	endif()

	if(WELD_COVERAGE)
		target_compile_options(${target} PRIVATE -fprofile-instr-generate -fcoverage-mapping)
		target_link_options(${target} PRIVATE -fprofile-instr-generate)
	endif()

	if(WELD_CLANG_TIDY)
		set(tidy "${WELD_CLANG_TIDY_EXE}")
		if(CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
			# clang-tidy in cl mode turns exceptions off again after the compile command's /EHsc.
			list(APPEND tidy --extra-arg=/EHsc)
		endif()
		set_target_properties(${target} PROPERTIES CXX_CLANG_TIDY "${tidy}")
	endif()
endfunction()
