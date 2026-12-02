# Unified title memory (#817): a buffer placed in title memory is that memory, in both directions
# and with no Map, where the host can wrap memory in a buffer (BX_UNIFIED_MEMORY=1, which the test
# sets for itself). Skips, by name, on a host that cannot.
add_executable(test_d3d12_unified_buffer main.cpp)
target_compile_definitions(test_d3d12_unified_buffer PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_unified_buffer PRIVATE d3d12_xs xmem kernel32 uuid)
