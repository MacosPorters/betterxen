# A write to the null page in the title's code is logged as a null-page access, not as a remap.
add_executable(test_veh_null_access main.cpp)
target_link_libraries(test_veh_null_access PRIVATE bx_runtime_veh xmem kernel32)
