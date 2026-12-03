# ID3D12Fence1::GetCreationFlags on an Xbox-layout fence returns the flags the fence was made with,
# through the host's ID3D12Fence1 (fences.cpp), not a stub. Skips without the Xbox-layout device.
add_executable(test_d3d12_fence_creation_flags main.cpp)
target_compile_definitions(test_d3d12_fence_creation_flags PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_fence_creation_flags PRIVATE d3d12_xs kernel32 uuid)
