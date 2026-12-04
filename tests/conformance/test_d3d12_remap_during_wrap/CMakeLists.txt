# A slow host call while title memory is wrapped in a host buffer must not hold up the title's
# remaps, and a remap of the same memory meanwhile must not be missed (#879). Sets
# BX_UNIFIED_MEMORY=1 and BX_TEST_UNIFIED_WRAP_DELAY_MS for itself. Skips, by name, on a host that
# cannot wrap memory in a buffer.
add_executable(test_d3d12_remap_during_wrap main.cpp)
target_compile_definitions(test_d3d12_remap_during_wrap PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_remap_during_wrap PRIVATE d3d12_xs xmem kernel32 uuid)
