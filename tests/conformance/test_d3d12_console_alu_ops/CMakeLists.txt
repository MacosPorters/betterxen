# Console ALU instructions translated by gfx10-translate, run on the host GPU through a console
# compute pipeline. Needs Mullion, bx_shader_bridge.dll and the GDK's PC dxcompiler.dll beside the
# shims (bx-cli run --gdk-libraries); skips without them.
add_executable(test_d3d12_console_alu_ops main.cpp)
target_compile_definitions(test_d3d12_console_alu_ops PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_console_alu_ops PRIVATE d3d12_xs kernel32 uuid)
