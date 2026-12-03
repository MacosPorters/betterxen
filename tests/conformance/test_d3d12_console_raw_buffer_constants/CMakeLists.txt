# A console shader reads, as a constant buffer, a buffer view made by
# CreatePlacedRawShaderResourceViewX and copied into its table with a plain memory copy. Needs
# Mullion, bx_shader_bridge.dll and the GDK's PC dxcompiler.dll beside the shims (bx-cli run
# --gdk-libraries); skips without them.
add_executable(test_d3d12_console_raw_buffer_constants main.cpp)
target_compile_definitions(test_d3d12_console_raw_buffer_constants PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_console_raw_buffer_constants PRIVATE d3d12_xs kernel32 uuid)
