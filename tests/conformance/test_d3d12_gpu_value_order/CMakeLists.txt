# GPU value writes and waits in title memory take effect in list order, without blocking the
# Execute call (#773). Needs a host with the Xbox-layout device interface; skips without.
add_executable(test_d3d12_gpu_value_order main.cpp)
target_compile_definitions(test_d3d12_gpu_value_order PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_gpu_value_order PRIVATE d3d12_xs kernel32 uuid)
