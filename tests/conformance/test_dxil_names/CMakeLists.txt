# The reader the shader gate uses to tell DXIL that calls console-only ("xbox.") operations from
# ordinary DXIL (shims/d3d12_xs/dxil_names.cpp), compiled into the test: on DXC 1.9.2609 outputs
# kept in the tree, and on bitcode this test writes itself from the LLVM bitstream format.
add_executable(test_dxil_names main.cpp "${BX_ROOT_DIR}/shims/d3d12_xs/dxil_names.cpp")
target_include_directories(test_dxil_names PRIVATE
    "${BX_ROOT_DIR}/shims/d3d12_xs"
    "${BX_ROOT_DIR}/shader-transpiler/crates/d3dmetal-harness/probe/shaders"
    "${BX_ROOT_DIR}/tests/conformance/test_d3dmetal_gpu_limits/shaders"
)
target_link_libraries(test_dxil_names PRIVATE kernel32)
