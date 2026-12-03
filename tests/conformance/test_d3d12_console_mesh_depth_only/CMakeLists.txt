# A console mesh-shader pipeline with no pixel shader (depth only) translated and drawn by DispatchMeshX
# (#814). Needs Mullion, bx_shader_bridge.dll and the GDK's PC dxcompiler.dll beside the shims
# (bx-cli run --gdk-libraries); skips without them.
add_executable(test_d3d12_console_mesh_depth_only main.cpp)
target_compile_definitions(test_d3d12_console_mesh_depth_only PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_console_mesh_depth_only PRIVATE d3d12_xs kernel32 uuid)
