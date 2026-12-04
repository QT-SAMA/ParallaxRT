# Standalone checks for the LAN streaming path helpers.
#
# The target compiles src/core/network_paths.cpp directly instead of linking
# parallaxrt_core: these checks must stay runnable on a build machine without
# OpenCV, ONNX Runtime or a CUDA toolkit.

add_executable(parallaxrt_paths_tests
    network_paths_tests.cpp
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/core/network_paths.cpp"
)

target_include_directories(parallaxrt_paths_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")
target_link_libraries(parallaxrt_paths_tests PRIVATE mpr advapi32)
target_compile_definitions(parallaxrt_paths_tests PRIVATE NOMINMAX UNICODE _UNICODE)

if(MSVC)
    target_compile_options(parallaxrt_paths_tests PRIVATE /W4 /permissive- /utf-8)
endif()

add_test(NAME network_paths COMMAND parallaxrt_paths_tests)
