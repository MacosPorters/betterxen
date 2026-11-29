# Synthetic conformance test for Xbox Series DirectStorage COM interfaces (IDStorage*X).
add_executable(test_xcrdapi_xbox main.cpp)
target_compile_definitions(test_xcrdapi_xbox PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_include_directories(test_xcrdapi_xbox PRIVATE "${BX_ABI_INCLUDE_DIR}" "${BX_ROOT_DIR}/shims/xcrdapi/dstorage")
target_link_libraries(test_xcrdapi_xbox PRIVATE xcrdapi bx_runtime_veh kernel32)

# Load this observer explicitly from a test-only directory. Keep the fixture
# DLL and its import library away from the real shim's build artifacts.
add_library(test_xcrdapi_guard_observer SHARED guard_observer.cpp)
set(guard_fixture_dir "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/xcrdapi_guard_fixture")
set_target_properties(test_xcrdapi_guard_observer PROPERTIES
    PREFIX ""
    OUTPUT_NAME xmem
    RUNTIME_OUTPUT_DIRECTORY "${guard_fixture_dir}"
    ARCHIVE_OUTPUT_DIRECTORY "${guard_fixture_dir}"
    LIBRARY_OUTPUT_DIRECTORY "${guard_fixture_dir}")
target_link_libraries(test_xcrdapi_guard_observer PRIVATE kernel32)
add_dependencies(test_xcrdapi_xbox test_xcrdapi_guard_observer)
