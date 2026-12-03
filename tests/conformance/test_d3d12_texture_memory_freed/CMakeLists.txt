# The host memory of a reserved placed texture is unmapped once the title unmaps the title memory
# under it, and mapped again at its next use after the title maps memory there again (#782).
# Needs a host with the Xbox-layout device interface; reads the shim log (BX_LOG_FILE).
add_executable(test_d3d12_texture_memory_freed main.cpp)
target_compile_definitions(test_d3d12_texture_memory_freed PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_texture_memory_freed PRIVATE d3d12_xs xmem kernel32 uuid)
