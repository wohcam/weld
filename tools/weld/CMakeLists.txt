include(GNUInstallDirs)

add_executable(weld_tool main.cpp)
if(WIN32)
	# Makes argv UTF-8, so file names outside the system code page survive.
	target_sources(weld_tool PRIVATE weld.manifest)
endif()
target_link_libraries(weld_tool PRIVATE weld::weld)
set_target_properties(weld_tool PROPERTIES OUTPUT_NAME weld CXX_SCAN_FOR_MODULES OFF)
weld_target_defaults(weld_tool)
install(TARGETS weld_tool RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
