# A stop request (#823): with BX_STOP_FILE set, d3d12_xs drains its host queues and ends the
# process itself (exit 143) once that file appears, instead of being killed with GPU work in flight.
# A queue that cannot drain makes it write BX_STOP_FILE + ".stalled" for the launcher instead.
add_executable(test_d3d12_stop_request main.cpp)
target_compile_definitions(test_d3d12_stop_request PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_stop_request PRIVATE d3d12_xs xmem kernel32 uuid)
