# Host buffers made for title memory bound by address are released once the title frees that
# memory (#782). Runs with unified memory off, so the bindings are copies. Needs Mullion; reads the
# shim log (BX_LOG_FILE, set by bx-cli run).
add_executable(test_d3d12_bound_memory_release main.cpp)
target_compile_definitions(test_d3d12_bound_memory_release PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_bound_memory_release PRIVATE d3d12_xs xmem kernel32 uuid)
