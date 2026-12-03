# Operations that name a unified placed buffer after the title mapped other pages under it (#866):
# texture copies, query resolves, predication, atomic copies and a UAV counter use the pages
# mapped there now. Needs a host that can wrap memory in a buffer (Mullion) and
# bx_shader_bridge.dll beside the shims; skips, by name, on a host that cannot wrap memory.
add_executable(test_d3d12_unified_remap main.cpp)
target_compile_definitions(test_d3d12_unified_remap PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_include_directories(test_d3d12_unified_remap PRIVATE
    "${BX_ROOT_DIR}/tests/conformance/shaders")
target_link_libraries(test_d3d12_unified_remap PRIVATE d3d12_xs xmem kernel32 uuid)
