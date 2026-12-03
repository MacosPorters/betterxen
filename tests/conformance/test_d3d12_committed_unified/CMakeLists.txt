# A committed buffer's XMemAlloc memory is shared with the host where the host can wrap it, so a
# large buffer the title keeps mapped reaches the GPU with no copy (#782). Needs Mullion (skips on
# a host that cannot wrap memory); reads the shim log (BX_LOG_FILE, set by bx-cli run).
add_executable(test_d3d12_committed_unified main.cpp)
target_compile_definitions(test_d3d12_committed_unified PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_committed_unified PRIVATE d3d12_xs kernel32 uuid)
