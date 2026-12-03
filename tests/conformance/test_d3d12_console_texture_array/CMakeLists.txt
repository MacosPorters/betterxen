# Descriptor indexing: a console compute shader reads a texture at a table entry it computes,
# translated and run on the host GPU. Needs Mullion, bx_shader_bridge.dll and the GDK's PC dxcompiler.dll beside the
# shims (bx-cli run --gdk-libraries); skips without them.
add_executable(test_d3d12_console_texture_array main.cpp)
target_compile_definitions(test_d3d12_console_texture_array PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_console_texture_array PRIVATE d3d12_xs kernel32 uuid)
