# A console pipeline reading a root-constants parameter is drawn (#744). Needs Mullion,
# bx_shader_bridge.dll and the GDK's PC dxcompiler.dll beside the shims (bx-cli run
# --gdk-libraries); skips without them.
add_executable(test_d3d12_console_root_constants main.cpp)
target_compile_definitions(test_d3d12_console_root_constants PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_console_root_constants PRIVATE d3d12_xs kernel32 uuid)
