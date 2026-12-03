# Buffers a title keeps mapped are synced by the pages the CPU changed, with no size limit, and a
# Map with a null read range keeps what the title wrote (#782). Runs with unified memory off, so
# committed buffers are copies. Needs a host with the Xbox-layout device interface; reads the shim
# log (BX_LOG_FILE, set by bx-cli run).
add_executable(test_d3d12_mapped_buffer_sync main.cpp)
target_compile_definitions(test_d3d12_mapped_buffer_sync PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_mapped_buffer_sync PRIVATE d3d12_xs kernel32 uuid)
