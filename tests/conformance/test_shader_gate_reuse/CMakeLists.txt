# The shader gate decides once per shader, PSO kind and stage (#818): recreating the same pipeline
# does not inspect or log the shader again. Needs bx_shader_bridge.dll next to the shims at run time.
add_executable(test_shader_gate_reuse main.cpp)
target_include_directories(test_shader_gate_reuse PRIVATE
    "${BX_ABI_INCLUDE_DIR}"
    "${BX_ROOT_DIR}/shader-transpiler/crates/d3dmetal-harness/probe/shaders"
)
target_link_libraries(test_shader_gate_reuse PRIVATE d3d12_xs kernel32)
