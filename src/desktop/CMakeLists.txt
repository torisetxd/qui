enable_language(C)
find_package(Vulkan REQUIRED)
find_program(GLSLC glslc REQUIRED)
pkg_check_modules(QUI_WAYLAND REQUIRED IMPORTED_TARGET wayland-client wayland-cursor xkbcommon)
add_library(qui_desktop STATIC vulkan_renderer.cpp)
add_library(qui::desktop ALIAS qui_desktop)
target_link_libraries(qui_desktop PUBLIC qui::qui PRIVATE Vulkan::Vulkan PkgConfig::QUI_WAYLAND)
target_include_directories(qui_desktop PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
foreach(shader ui.vert ui.frag)
  add_custom_command(OUTPUT ${shader}.inc
    COMMAND ${GLSLC} -O -mfmt=c ${CMAKE_CURRENT_SOURCE_DIR}/${shader} -o ${shader}.inc
    DEPENDS ${shader} VERBATIM)
  target_sources(qui_desktop PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/${shader}.inc)
endforeach()

find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)
foreach(protocol xdg-shell blur ext-background-effect-v1)
  set(xml ${CMAKE_CURRENT_SOURCE_DIR}/${protocol}.xml)
  add_custom_command(OUTPUT ${protocol}-client-protocol.h ${protocol}-protocol.c
    COMMAND ${WAYLAND_SCANNER} client-header ${xml} ${protocol}-client-protocol.h
    COMMAND ${WAYLAND_SCANNER} private-code ${xml} ${protocol}-protocol.c
    DEPENDS ${xml} VERBATIM)
  target_sources(qui_desktop PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/${protocol}-protocol.c
    ${CMAKE_CURRENT_BINARY_DIR}/${protocol}-client-protocol.h)
endforeach()
target_sources(qui_desktop PRIVATE window.cpp)
