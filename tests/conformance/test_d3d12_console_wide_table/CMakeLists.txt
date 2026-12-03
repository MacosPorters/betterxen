# A console shader reads table entry 12, past the 8 entries the widened root signature used to
# cover (#751). Needs Mullion, bx_shader_bridge.dll and the GDK's PC dxcompiler.dll beside the shims
# (bx-cli run --gdk-libraries); skips without them.
add_executable(test_d3d12_console_wide_table main.cpp)
target_compile_definitions(test_d3d12_console_wide_table PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_console_wide_table PRIVATE d3d12_xs kernel32 uuid)
