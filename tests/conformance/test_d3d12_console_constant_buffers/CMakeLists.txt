# 300 translated draws in one submission, each with its own 64 KiB constant buffer (18.75 MiB in
# all): every draw reads its own constants. Built twice: through the constant ring with
# BX_UNIFIED_MEMORY=0 (test_d3d12_console_constant_ring), and read in place from unified title
# memory with nothing copied (test_d3d12_console_constant_in_place; skips on a host that cannot
# wrap memory). Both need dxcompiler.dll beside the shims (bx-cli run --gdk-libraries).
foreach(variant ring in_place)
    set(name test_d3d12_console_constant_${variant})
    add_executable(${name} main.cpp)
    target_compile_definitions(${name} PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
    if(variant STREQUAL "in_place")
        target_compile_definitions(${name} PRIVATE BX_IN_PLACE)
    endif()
    target_link_libraries(${name} PRIVATE d3d12_xs xmem kernel32 uuid)
endforeach()
