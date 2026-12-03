# GPU value writes into unified title memory take effect in the command list: a copy recorded
# after them in the same list reads the values (gpu_writes.cpp, ADR 0011). Skips on a host that
# cannot wrap memory in a buffer, and when BX_UNIFIED_MEMORY=0 or BX_GPU_WRITES_IN_LIST=0.
add_executable(test_d3d12_gpu_write_in_list main.cpp)
target_compile_definitions(test_d3d12_gpu_write_in_list PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_gpu_write_in_list PRIVATE d3d12_xs xmem kernel32 uuid)
