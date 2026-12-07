# Placed 2D textures with unsupported SampleDesc counts or quality levels are sanitized against host support.
add_executable(test_d3d12_placed_sample_desc main.cpp)
target_compile_definitions(test_d3d12_placed_sample_desc PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_placed_sample_desc PRIVATE d3d12_xs kernel32 uuid)
