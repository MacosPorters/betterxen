# The mapping listener and bx_xmem_map_range (abi/include/bx_xmem_internal.h, #817): xmem tells a
# consumer which ranges of title memory change, and maps recorded page slots on request.
add_executable(test_xmem_mapping_listener main.cpp)
target_include_directories(test_xmem_mapping_listener PRIVATE "${BX_ABI_INCLUDE_DIR}")
target_link_libraries(test_xmem_mapping_listener PRIVATE xmem kernel32)
