# Execution masks in a console compute group of two waves, translated and run on the host GPU.
# Needs Mullion, bx_shader_bridge.dll and the GDK's PC dxcompiler.dll beside the shims
# (bx-cli run --gdk-libraries); skips without them.
add_executable(test_d3d12_console_wave_masks main.cpp)
target_compile_definitions(test_d3d12_console_wave_masks PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_console_wave_masks PRIVATE d3d12_xs kernel32 uuid)
