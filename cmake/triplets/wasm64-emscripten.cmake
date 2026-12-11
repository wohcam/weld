# vcpkg's community wasm32-emscripten triplet with 64-bit memory, as weld's sizes are 64-bit, and with BLAKE3 built from
# its portable code: Emscripten reports an x86 processor, and BLAKE3 would otherwise ask for x86 vector instructions.
set(VCPKG_ENV_PASSTHROUGH_UNTRACKED EMSCRIPTEN_ROOT EMSDK PATH)

if(NOT DEFINED ENV{EMSCRIPTEN_ROOT})
	find_path(EMSCRIPTEN_ROOT "emcc")
else()
	set(EMSCRIPTEN_ROOT "$ENV{EMSCRIPTEN_ROOT}")
endif()
if(NOT EMSCRIPTEN_ROOT)
	if(NOT DEFINED ENV{EMSDK})
		message(FATAL_ERROR "The emcc compiler not found in PATH")
	endif()
	set(EMSCRIPTEN_ROOT "$ENV{EMSDK}/upstream/emscripten")
endif()
if(NOT EXISTS "${EMSCRIPTEN_ROOT}/cmake/Modules/Platform/Emscripten.cmake")
	message(FATAL_ERROR "Emscripten.cmake toolchain file not found")
endif()

# vcpkg knows no wasm64; the toolchain makes pointers and sizes 64-bit.
set(VCPKG_TARGET_ARCHITECTURE wasm32)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)
set(VCPKG_CMAKE_SYSTEM_NAME Emscripten)
set(VCPKG_CHAINLOAD_TOOLCHAIN_FILE "${CMAKE_CURRENT_LIST_DIR}/wasm64-emscripten-toolchain.cmake")
if(PORT STREQUAL "blake3")
	set(VCPKG_CMAKE_CONFIGURE_OPTIONS -DBLAKE3_SIMD_TYPE=none)
endif()
