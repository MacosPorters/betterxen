# Console compute pipelines translated at first dispatch (#746). Needs D3DMetal,
# bx_shader_bridge.dll and the GDK's PC dxcompiler.dll beside the shims
# (bx-cli run --gdk-libraries); skips without them.
add_executable(test_d3d12_console_compute main.cpp)
target_compile_definitions(test_d3d12_console_compute PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_console_compute PRIVATE d3d12_xs kernel32 uuid)
