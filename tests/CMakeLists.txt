find_package(GTest CONFIG REQUIRED)
include(GoogleTest)

set(weld_test_properties "")
if(WELD_COVERAGE)
	find_program(WELD_LLVM_PROFDATA NAMES llvm-profdata REQUIRED)
	find_program(WELD_LLVM_COV NAMES llvm-cov REQUIRED)
	set(profiles "${PROJECT_BINARY_DIR}/coverage")
	set(weld_test_properties ENVIRONMENT "LLVM_PROFILE_FILE=${profiles}/%p.profraw" FIXTURES_REQUIRED weld_coverage)
endif()

add_subdirectory(unit)

if(WELD_COVERAGE)
	add_test(NAME coverage_clean COMMAND "${CMAKE_COMMAND}" -E rm -rf "${profiles}")
	set_tests_properties(coverage_clean PROPERTIES FIXTURES_SETUP weld_coverage)
	add_test(NAME coverage_report COMMAND "${CMAKE_COMMAND}"
		"-DPROFDATA=${WELD_LLVM_PROFDATA}" "-DLLVM_COV=${WELD_LLVM_COV}" "-DPROFILES=${profiles}"
		"-DSOURCES=${PROJECT_SOURCE_DIR}/src" "-DBINARIES=$<TARGET_FILE:weld_unit_tests>"
		-P "${PROJECT_SOURCE_DIR}/cmake/WeldCoverage.cmake")
	set_tests_properties(coverage_report PROPERTIES FIXTURES_CLEANUP weld_coverage)
endif()
