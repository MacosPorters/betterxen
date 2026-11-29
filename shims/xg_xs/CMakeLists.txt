bx_add_shim_dll(xg_xs xg_xs xg_xs.def
    xg_xbox.cpp
)
target_link_libraries(xg_xs PRIVATE bx_runtime_veh kernel32)
