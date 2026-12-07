# Console compute buffer_store_format_xyzw typed UAV stores. Needs Mullion,
# bx_shader_bridge.dll and dxcompiler.dll beside the shims (bx-cli run --gdk-libraries).
add_executable(test_d3d12_console_buffer_store_format main.cpp)
target_compile_definitions(test_d3d12_console_buffer_store_format PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_console_buffer_store_format PRIVATE d3d12_xs kernel32 uuid)
