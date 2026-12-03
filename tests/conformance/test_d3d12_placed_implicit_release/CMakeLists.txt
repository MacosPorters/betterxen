# Host resources made for views of placed memory (CreatePlacedRawShaderResourceViewX) are released
# once the title places something else in that memory (#782). Needs Mullion; reads the shim log
# (BX_LOG_FILE, set by bx-cli run).
add_executable(test_d3d12_placed_implicit_release main.cpp)
target_compile_definitions(test_d3d12_placed_implicit_release PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_placed_implicit_release PRIVATE d3d12_xs kernel32 uuid)
