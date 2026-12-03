# Console pipelines translated at first draw (#720). Needs Mullion, bx_shader_bridge.dll and the
# GDK's PC dxcompiler.dll beside the shims (bx-cli run --gdk-libraries); skips without them.
add_executable(test_d3d12_console_pipeline_first_draw main.cpp)
target_compile_definitions(test_d3d12_console_pipeline_first_draw PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_console_pipeline_first_draw PRIVATE d3d12_xs kernel32 uuid)
