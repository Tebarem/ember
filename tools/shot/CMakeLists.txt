# shot renders an HTML file to a BMP picture with no window. It uses the public API only (include/ember/ember.h and SDL3), so
# it builds in every configuration: shared or static libember, with or without the tests.
add_executable(shot shot.c)
target_include_directories(shot PRIVATE "${CMAKE_SOURCE_DIR}/include")
target_link_libraries(shot PRIVATE ember SDL3::SDL3-static)
ember_set_warnings(shot)
ember_set_sanitizers(shot)
add_dependencies(shot ember_shaders)
