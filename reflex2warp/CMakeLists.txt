cmake_minimum_required(VERSION 3.20)
project(reflex2warp LANGUAGES C CXX)

# Nuclear Option ATW native runtime (NoAtwNative.dll — standalone zero-ReShade BepInEx runtime)
# plus legacy ReShade add-on target (reflex2warp.addon64) and raw mouse helper (reflex2warp_input.exe).
# 64-bit Windows, MSVC.

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# MinHook and optional NGX SDK headers (only needed for legacy Latewarp A/B): build.bat fetches them into deps\.
set(R2W_DEPS ${CMAKE_CURRENT_SOURCE_DIR}/deps CACHE PATH "Folder holding minhook/ and Streamline/ (build.bat fetches both)")
set(MINHOOK_DIR ${R2W_DEPS}/minhook)
set(NGX_INCLUDE ${R2W_DEPS}/Streamline/external/ngx-sdk/include)
if(NOT EXISTS ${MINHOOK_DIR}/include/MinHook.h OR NOT EXISTS ${NGX_INCLUDE}/nvsdk_ngx_defs.h)
    message(FATAL_ERROR "MinHook or the NGX SDK headers are missing from ${R2W_DEPS}. Run build.bat once: it fetches them.")
endif()

add_library(minhook STATIC
    ${MINHOOK_DIR}/src/buffer.c
    ${MINHOOK_DIR}/src/hook.c
    ${MINHOOK_DIR}/src/trampoline.c
    ${MINHOOK_DIR}/src/hde/hde64.c)
target_include_directories(minhook PUBLIC ${MINHOOK_DIR}/include)

# Standalone BepInEx-loaded native D3D12 ATW runtime (ZERO ReShade / ZERO ImGui).
add_library(NoAtwNative SHARED
    src/standalone_host.cpp
    src/camera.cpp
    src/hooks.cpp
    src/input_client.cpp
    src/no_bridge.cpp
    src/overlay.cpp
    src/settings.cpp
    src/warp.cpp)
set_target_properties(NoAtwNative PROPERTIES PREFIX "" SUFFIX ".dll")
target_include_directories(NoAtwNative PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared
    ${NGX_INCLUDE}
    ${MINHOOK_DIR}/src)
target_compile_definitions(NoAtwNative PRIVATE NO_ATW_STANDALONE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
target_compile_options(NoAtwNative PRIVATE /W3 /permissive- /utf-8 /Zc:__cplusplus)
target_link_libraries(NoAtwNative PRIVATE minhook mincore)

# Legacy ReShade add-on target (optional).
add_library(reflex2warp SHARED
    src/main.cpp
    src/camera.cpp
    src/hooks.cpp
    src/ue4_view.cpp
    src/hud_capture.cpp
    src/input_client.cpp
    src/no_bridge.cpp
    src/overlay.cpp
    src/settings.cpp
    src/warp.cpp)
set_target_properties(reflex2warp PROPERTIES PREFIX "" SUFFIX ".addon64")
target_include_directories(reflex2warp PRIVATE
    third_party/reshade/include
    third_party/imgui
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared
    ${NGX_INCLUDE}
    ${MINHOOK_DIR}/src)
target_compile_definitions(reflex2warp PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
target_compile_options(reflex2warp PRIVATE /W3 /permissive- /utf-8 /Zc:__cplusplus)
target_link_libraries(reflex2warp PRIVATE minhook mincore)

add_executable(reflex2warp_input WIN32 input_helper/main.cpp)
target_compile_definitions(reflex2warp_input PRIVATE UNICODE _UNICODE)
target_compile_options(reflex2warp_input PRIVATE /W3 /permissive- /utf-8)

# Developer checks stay out of the game directory, even with a custom output path.
add_executable(check_shaders EXCLUDE_FROM_ALL tools/check_shaders.cpp)
add_executable(check_frame_generation EXCLUDE_FROM_ALL tools/check_frame_generation.cpp)
add_executable(check_composite EXCLUDE_FROM_ALL tools/check_composite.cpp
    src/camera.cpp src/hooks.cpp src/ue4_view.cpp src/input_client.cpp src/no_bridge.cpp src/overlay.cpp src/settings.cpp)
target_include_directories(check_composite PRIVATE third_party/reshade/include third_party/imgui ${CMAKE_CURRENT_SOURCE_DIR}/../shared ${NGX_INCLUDE} ${MINHOOK_DIR}/src)
target_compile_definitions(check_composite PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
target_compile_options(check_composite PRIVATE /W3 /permissive- /utf-8 /Zc:__cplusplus)
target_link_libraries(check_composite PRIVATE minhook d3d12 mincore)
set_target_properties(check_shaders check_frame_generation check_composite PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/check")
add_custom_target(check
    COMMAND check_frame_generation
    COMMAND check_shaders
    COMMAND check_composite
    DEPENDS check_frame_generation check_shaders check_composite
    VERBATIM)
