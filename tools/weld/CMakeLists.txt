include(GNUInstallDirs)

add_executable(weld_tool main.cpp)
if(WIN32)
	# Makes argv UTF-8, so file names outside the system code page survive.
	target_sources(weld_tool PRIVATE weld.manifest)
endif()
target_link_libraries(weld_tool PRIVATE weld::weld)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT (WELD_SANITIZERS OR WELD_FUZZ OR WELD_COVERAGE))
	# Loading libstdc++ and libgcc_s doubles the tool's start, which small patches feel.
	target_link_options(weld_tool PRIVATE -static-libstdc++ -static-libgcc)
endif()
set_target_properties(weld_tool PROPERTIES OUTPUT_NAME weld CXX_SCAN_FOR_MODULES OFF)
weld_target_defaults(weld_tool)
if(WELD_IPO_ENABLED)
	set_property(TARGET weld_tool PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
endif()
install(TARGETS weld_tool RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
