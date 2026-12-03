# A translated console pipeline binds input elements to the vertex shader's inputs by semantic,
# not by their order in the input layout. Needs Mullion, bx_shader_bridge.dll and the GDK's PC
# dxcompiler.dll beside the shims (bx-cli run --gdk-libraries); skips without them.
add_executable(test_d3d12_console_input_semantics main.cpp)
target_compile_definitions(test_d3d12_console_input_semantics PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_console_input_semantics PRIVATE d3d12_xs kernel32 uuid)
