# Pipeline state streams written with the GDK's subobject numbering (AS 23, MS 24, Xbox-only 25..29)
# through d3d12_xs.dll. Needs bx_shader_bridge.dll beside the shims and BX_LOG_FILE (bx-cli run --log).
add_executable(test_d3d12_xbox_stream_subobjects main.cpp)
target_include_directories(test_d3d12_xbox_stream_subobjects PRIVATE
    "${BX_ABI_INCLUDE_DIR}"
    "${BX_ROOT_DIR}/shader-transpiler/crates/d3dmetal-harness/probe/shaders"
)
target_link_libraries(test_d3d12_xbox_stream_subobjects PRIVATE d3d12_xs kernel32)
