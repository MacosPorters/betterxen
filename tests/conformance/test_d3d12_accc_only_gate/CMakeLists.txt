# A DXBC container with console code (ACCC) and no DXIL that the shader bridge cannot inspect is
# refused by the shader gate, not handed to D3DMetal. Needs a host with the Xbox-layout device
# interface; skips without.
add_executable(test_d3d12_accc_only_gate main.cpp)
target_compile_definitions(test_d3d12_accc_only_gate PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_accc_only_gate PRIVATE d3d12_xs kernel32 uuid)
