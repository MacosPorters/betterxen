bx_add_shim_dll(d3d12_xs d3d12_xs d3d12_xs.def
    d3d12_xs.cpp
    vmem.cpp
    presentx.cpp
    proxy.cpp
    proxy_generated.cpp
    shader_gate.cpp
    dxil_names.cpp
    xbox_facade.cpp
    frame_pacing.cpp
    placed_x.cpp
    gdk_xg.cpp
    descriptor_heaps.cpp
    committed.cpp
    console_formats.cpp
    pipelines.cpp
    console_pipelines.cpp
    console_descriptors.cpp
    rect_list.cpp
    gpu_writes.cpp
    fences.cpp
    presentx_xbox.cpp
    page_mappings.cpp
    title_memory.cpp
    unified_memory.cpp
    xbox_tables_generated.cpp
)
target_link_libraries(d3d12_xs PRIVATE bx_runtime_veh xmem kernel32 user32 dxguid)
