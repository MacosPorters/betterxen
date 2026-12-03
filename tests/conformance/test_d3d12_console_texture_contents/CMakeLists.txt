# Texture contents in title memory reach a translated draw (#745). Needs Mullion,
# bx_shader_bridge.dll and the GDK's PC dxcompiler.dll beside the shims (bx-cli run
# --gdk-libraries); skips without them.
#
# A stand-in for the GDK's XG library with a layout the test writes by hand, built as xg_xs.dll in
# its own folder so it never replaces the xg_xs shim beside the other DLLs. The test loads it by
# full path.
add_library(test_texture_contents_fake_xg SHARED fake_xg.cpp)
set_target_properties(test_texture_contents_fake_xg PROPERTIES OUTPUT_NAME xg_xs PREFIX ""
                      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/texture_contents_fake_xg"
                      ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/texture_contents_fake_xg_lib")
target_link_libraries(test_texture_contents_fake_xg PRIVATE kernel32)

add_executable(test_d3d12_console_texture_contents main.cpp)
target_compile_definitions(test_d3d12_console_texture_contents PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_console_texture_contents PRIVATE d3d12_xs kernel32 uuid)
add_dependencies(test_d3d12_console_texture_contents test_texture_contents_fake_xg)
