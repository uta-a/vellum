cmake_minimum_required(VERSION 3.22.1)
project(vellum CXX C)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# NativeActivity 用のグルーコード（NDK 同梱）
add_library(native_app_glue STATIC
    ${ANDROID_NDK}/sources/android/native_app_glue/android_native_app_glue.c)
target_include_directories(native_app_glue PUBLIC
    ${ANDROID_NDK}/sources/android/native_app_glue)

# prefab 経由で openxr_loader_for_android の AAR から提供される
find_package(OpenXR REQUIRED CONFIG)

add_library(vellum SHARED
    main.cpp
    xr/xr_context.cpp
    xr/params.cpp
    xr/hand_tracking_logic.cpp
    net/net_client.cpp
    net/net_protocol.cpp
    net/connection_store.cpp
    net/discovery_protocol.cpp
    net/lan_discovery.cpp
    video/layer_viewer.cpp
    video/display_timing.cpp
    video/video_decoder.cpp
    video/video_sync.cpp
    ui/screen_layout.cpp
    ui/screen_ui.cpp
    ui/ui_canvas.cpp
    ui/spatial_ui.cpp
    audio/audio_player.cpp
    # LZ4 r1.10.0 の単一ファイル実装
    third_party/lz4.c)

target_include_directories(vellum PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/xr
    ${CMAKE_CURRENT_SOURCE_DIR}/net
    ${CMAKE_CURRENT_SOURCE_DIR}/video
    ${CMAKE_CURRENT_SOURCE_DIR}/ui
    ${CMAKE_CURRENT_SOURCE_DIR}/audio)

# ANativeActivity_onCreate はグルー側で定義され、どこからも参照されないため
# 明示的に未定義シンボルとして残さないとリンカに捨てられる
set_target_properties(vellum PROPERTIES
    LINK_FLAGS "-u ANativeActivity_onCreate")

target_link_libraries(vellum PRIVATE
    native_app_glue
    OpenXR::openxr_loader
    EGL
    GLESv3
    android
    log
    mediandk
    aaudio)
