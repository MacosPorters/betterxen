# Indirect dispatch whose arguments lie in unified title memory (#824): the GPU runs the group
# counts the title's memory holds when the command executes, written by the CPU or by earlier GPU
# work in the same list. Needs a host that can wrap memory in a buffer (Mullion) and
# bx_shader_bridge.dll beside the shims; skips, by name, on a host that cannot wrap memory.
add_executable(test_d3d12_unified_indirect main.cpp)
target_compile_definitions(test_d3d12_unified_indirect PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_include_directories(test_d3d12_unified_indirect PRIVATE
    "${BX_ROOT_DIR}/shader-transpiler/crates/d3dmetal-harness/probe/shaders")
target_link_libraries(test_d3d12_unified_indirect PRIVATE d3d12_xs xmem kernel32 uuid)
