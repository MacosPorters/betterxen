# Descriptor indexing of textures and buffers (#822): a console compute shader reads a texture and a
# buffer at table entries it computes, translated and run on the host GPU. Needs Mullion,
# bx_shader_bridge.dll and the GDK's PC dxcompiler.dll beside the shims (bx-cli run --gdk-libraries);
# skips without them.
add_executable(test_d3d12_console_computed_descriptors main.cpp)
target_compile_definitions(test_d3d12_console_computed_descriptors PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_console_computed_descriptors PRIVATE d3d12_xs kernel32 uuid)
