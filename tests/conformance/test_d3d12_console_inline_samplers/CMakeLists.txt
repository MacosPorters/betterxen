# Translated console draws with wrap and clamp samplers built from constants in the shader (#750).
add_executable(test_d3d12_console_inline_samplers main.cpp)
target_compile_definitions(test_d3d12_console_inline_samplers PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_console_inline_samplers PRIVATE d3d12_xs kernel32 uuid)
