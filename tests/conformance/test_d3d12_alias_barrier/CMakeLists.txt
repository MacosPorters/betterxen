# Aliasing barriers for unified title memory (#824): arguments the GPU writes through one buffer the
# title placed are read by an indirect dispatch through another placed at the same address, and the
# title records no aliasing barrier. Needs a host that can wrap memory in a buffer (Mullion) and
# bx_shader_bridge.dll beside the shims; skips, by name, on a host that cannot wrap memory.
add_executable(test_d3d12_alias_barrier main.cpp)
target_compile_definitions(test_d3d12_alias_barrier PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_include_directories(test_d3d12_alias_barrier PRIVATE
    "${BX_ROOT_DIR}/tests/conformance/shaders")
target_link_libraries(test_d3d12_alias_barrier PRIVATE d3d12_xs xmem kernel32 uuid)
