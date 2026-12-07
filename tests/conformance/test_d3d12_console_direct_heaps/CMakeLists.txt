# Translated SM 6.6 resource and sampler heap indexing (#715).
add_executable(test_d3d12_console_direct_heaps main.cpp)
target_compile_definitions(test_d3d12_console_direct_heaps PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_console_direct_heaps PRIVATE d3d12_xs kernel32 uuid)
