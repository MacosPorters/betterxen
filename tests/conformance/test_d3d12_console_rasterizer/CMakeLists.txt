# Console graphics pipelines whose rasterizer state requests conservative rasterization or an
# unsupported forced sample count still compile and draw on hosts without those features.
add_executable(test_d3d12_console_rasterizer main.cpp)
target_compile_definitions(test_d3d12_console_rasterizer PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_console_rasterizer PRIVATE d3d12_xs kernel32 uuid)
