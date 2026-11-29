add_executable(test_xmem_working_set main.cpp)
target_include_directories(test_xmem_working_set PRIVATE "${BX_ABI_INCLUDE_DIR}")
target_link_libraries(test_xmem_working_set PRIVATE xmem bx_runtime_veh kernel32)
