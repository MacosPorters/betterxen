# Typed buffer loads (buffer_load_format_*) unpacked by a format code (#822). Needs Mullion,
# bx_shader_bridge.dll and the GDK's PC dxcompiler.dll beside the shims
# (bx-cli run --gdk-libraries); skips without them.
add_executable(test_d3d12_console_typed_buffer_formats main.cpp)
target_compile_definitions(test_d3d12_console_typed_buffer_formats PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_console_typed_buffer_formats PRIVATE d3d12_xs kernel32 uuid)
