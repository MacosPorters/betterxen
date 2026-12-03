# Views of placed memory whose descriptions alternate at one address take their retired host
# resources back instead of making new ones. Needs D3DMetal; reads the shim log (BX_LOG_FILE, set by
# bx-cli run). The contents checks also need bx_shader_bridge.dll and the GDK's PC dxcompiler.dll
# beside the shims (bx-cli run --gdk-libraries) and are skipped without them.
add_executable(test_d3d12_placed_shadow_reuse main.cpp)
target_compile_definitions(test_d3d12_placed_shadow_reuse PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_placed_shadow_reuse PRIVATE d3d12_xs kernel32 uuid)
