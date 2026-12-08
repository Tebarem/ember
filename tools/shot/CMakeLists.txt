# shot renders an HTML file to a BMP picture with no window. It uses the public API only (include/ember/ember.h and SDL3), so
# it builds with a shared or a static libember, with or without the tests. It is left out of a shared build with
# EMBER_SDL_EXTERNAL: that libember takes SDL3 and SDL_image from its host at load time, and this tool brings neither.
if(NOT (EMBER_SHARED AND EMBER_SDL_EXTERNAL))
    add_executable(shot shot.c)
    target_include_directories(shot PRIVATE "${CMAKE_SOURCE_DIR}/include")
    target_link_libraries(shot PRIVATE ember SDL3::SDL3-static)
    ember_set_warnings(shot)
    ember_set_sanitizers(shot)
    add_dependencies(shot ember_shaders)
endif()
