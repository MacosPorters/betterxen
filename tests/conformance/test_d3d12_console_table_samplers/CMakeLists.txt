# Translated console draws with wrap and clamp from the title's sampler table (#750).
add_executable(test_d3d12_console_table_samplers main.cpp)
target_compile_definitions(test_d3d12_console_table_samplers PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_console_table_samplers PRIVATE d3d12_xs kernel32 uuid)
