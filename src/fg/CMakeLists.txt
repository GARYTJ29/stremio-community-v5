# stremio_fg.dll: DLSS Frame Generation bridge loaded by libmpv's vf_dlssfg.
#
# Needs NVIDIA's public DLSS SDK headers + static library, which are not stored
# in this repository. Fetch them with utils/fg/fetch-dlss-sdk.sh (into
# deps/dlss-sdk) or point DLSS_SDK_ROOT at an existing checkout.

# Also buildable on its own: cmake -S src/fg -B build-fg -G Ninja
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    cmake_minimum_required(VERSION 3.16)
    project(stremio_fg CXX)
    set(CMAKE_CXX_STANDARD 20)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

set(DLSS_SDK_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../deps/dlss-sdk" CACHE PATH "NVIDIA DLSS SDK root (v310.9.16)")

if(NOT EXISTS "${DLSS_SDK_ROOT}/include/nvsdk_ngx_helpers_dlssg_d3d.h")
    message(WARNING "DLSS SDK not found at ${DLSS_SDK_ROOT}; stremio_fg (frame generation) will not be built. "
                    "Run utils/fg/fetch-dlss-sdk.sh.")
    return()
endif()

add_library(stremio_fg SHARED
    stremio_fg.h
    stremio_fg.cpp
    veyra/dlssg.h
    veyra/dlssg.cpp
)
target_include_directories(stremio_fg PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${DLSS_SDK_ROOT}/include")
target_compile_definitions(stremio_fg PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_compile_options(stremio_fg PRIVATE /W3 /EHa /utf-8)
# nvsdk_ngx_s = NGX static loader built for the static CRT (/MT), matching this project.
target_link_libraries(stremio_fg PRIVATE
    "${DLSS_SDK_ROOT}/lib/Windows_x86_64/x64/$<IF:$<CONFIG:Debug>,nvsdk_ngx_s_dbg.lib,nvsdk_ngx_s.lib>"
    d3d11 d3d12 dxgi d3dcompiler advapi32)

add_executable(stremio_fg_smoke tests/fg_smoke.cpp)
target_include_directories(stremio_fg_smoke PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(stremio_fg_smoke PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_link_libraries(stremio_fg_smoke PRIVATE stremio_fg d3d11 dxgi)
