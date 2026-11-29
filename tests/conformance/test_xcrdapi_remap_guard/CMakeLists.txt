add_executable(test_xcrdapi_remap_guard main.cpp)
target_compile_definitions(test_xcrdapi_remap_guard PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_include_directories(test_xcrdapi_remap_guard PRIVATE "${BX_ABI_INCLUDE_DIR}"
    "${BX_ROOT_DIR}/shims/xcrdapi" "${BX_ROOT_DIR}/shims/xcrdapi/dstorage")
target_link_libraries(test_xcrdapi_remap_guard PRIVATE xcrdapi xmem kernel32 uuid)
