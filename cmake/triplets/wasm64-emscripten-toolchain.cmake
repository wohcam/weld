# Emscripten's toolchain chooses 64-bit sizes when CMAKE_C_FLAGS asks for 64-bit memory as it is read, so the flag is
# set before it is included.
set(CMAKE_C_FLAGS "-m64 ${CMAKE_C_FLAGS}")
set(CMAKE_CXX_FLAGS "-m64 ${CMAKE_CXX_FLAGS}")
set(CMAKE_EXE_LINKER_FLAGS "-m64 ${CMAKE_EXE_LINKER_FLAGS}")
if(DEFINED ENV{EMSCRIPTEN_ROOT})
	include("$ENV{EMSCRIPTEN_ROOT}/cmake/Modules/Platform/Emscripten.cmake")
else()
	include("$ENV{EMSDK}/upstream/emscripten/cmake/Modules/Platform/Emscripten.cmake")
endif()
