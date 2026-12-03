# PresentX composes its planes (premultiplied alpha, source and destination rectangles). Needs
# Mullion and the GDK's PC dxcompiler.dll beside the shims (bx-cli run --gdk-libraries); skips
# without them.
add_executable(test_d3d12_presentx_planes main.cpp)
target_compile_definitions(test_d3d12_presentx_planes PRIVATE WIDL_EXPLICIT_AGGREGATE_RETURNS)
target_link_libraries(test_d3d12_presentx_planes PRIVATE d3d12_xs kernel32 user32 uuid)
