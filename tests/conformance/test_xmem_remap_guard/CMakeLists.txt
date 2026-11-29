add_executable(test_xmem_remap_guard main.cpp)
target_include_directories(test_xmem_remap_guard PRIVATE "${BX_ABI_INCLUDE_DIR}")
target_link_libraries(test_xmem_remap_guard PRIVATE xmem kernel32)
