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
