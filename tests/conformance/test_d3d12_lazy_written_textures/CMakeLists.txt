# GPU-written placed textures (render target, depth) get host memory at their first use, and a
# clear right after that first use keeps its data (#782). Needs a host with the Xbox-layout device interface; skips without.
add_executable(test_d3d12_lazy_written_textures main.cpp)
target_compile_definitions(test_d3d12_lazy_written_textures PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_lazy_written_textures PRIVATE d3d12_xs kernel32 uuid)
