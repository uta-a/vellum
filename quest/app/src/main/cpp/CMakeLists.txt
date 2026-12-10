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
    xr_context.cpp
    layer_viewer.cpp
    net_client.cpp
    net_protocol.cpp
    display_timing.cpp
    params.cpp
    connection_store.cpp
    discovery_protocol.cpp
    lan_discovery.cpp
    status_hud.cpp
    hud_overlay.cpp
    screen_layout.cpp
    screen_ui.cpp
    ui_canvas.cpp
    spatial_ui.cpp
    audio_player.cpp
    video_decoder.cpp
    video_sync.cpp
    # LZ4 r1.10.0 の単一ファイル実装（lib/lz4.c, lib/lz4.h をそのまま取り込んだもの）
    third_party/lz4.c)

target_include_directories(vellum PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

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
    # video_decoder.cpp の AMediaCodec / AMediaFormat（NDK MediaCodec）用。
    # ANativeWindow_fromSurface と ASurfaceTexture_* は libandroid.so 側にあるので android で足りる
    mediandk
    # audio_player.cpp の低遅延 AAudio 再生用（API 26+、Quest 3S は API 32+）
    aaudio)
