cmake_minimum_required(VERSION 3.22.1)
if(APPLE)
    # ScreenCaptureKit 音声キャプチャ等の macOS 13+ API を前提とする
    set(CMAKE_OSX_DEPLOYMENT_TARGET "13.0" CACHE STRING "Minimum macOS deployment version")
endif()
project(vellum_server CXX C)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT WIN32 AND NOT APPLE)
    message(FATAL_ERROR "vellum-server targets Windows or macOS")
endif()

if(APPLE)
    enable_language(OBJCXX)
endif()

if(MSVC)
    # ソースは UTF-8（コメントが日本語）。/utf-8 がないと MSVC が既定のコードページで読む
    add_compile_options(/utf-8)
endif()

# LZ4 は FetchContent ではなく lib/lz4.{c,h} を third_party に置く（v1.10.0）。
# 理由:
#   - lz4 本家の CMake は build/cmake 以下にあり、FetchContent では SOURCE_SUBDIR の指定と
#     古い cmake_minimum_required の扱いが必要になる。必要なのは lz4.c と lz4.h の 2 ファイルだけ
#   - 既に stb_image.h を third_party に直接置いており（quest 側も同じ）、構成をそろえる
#   - ネットワークなしでビルドでき、Quest 側に同じソースを持ち込むときもバージョンがずれない
add_library(lz4 STATIC third_party/lz4/lz4.c)
target_include_directories(lz4 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

# 自分で書いたコードにだけ厳しめの警告を付ける（third_party は対象外）
if(MSVC)
    set(VELLUM_WARNINGS /W4)
else()
    set(VELLUM_WARNINGS -Wall -Wextra)
endif()

# プロトコルとタイル処理。テストからも使うので静的ライブラリに分けておく
add_library(vellum_core STATIC
    src/protocol.cpp
    src/tiles.cpp
    src/encoder.cpp
    src/address.cpp
    src/annexb.cpp
    src/video_session.cpp
    src/discovery.cpp
    src/multi_screen.cpp)
target_include_directories(vellum_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(vellum_core PUBLIC lz4)
target_compile_options(vellum_core PRIVATE ${VELLUM_WARNINGS})

# ハードウェア HEVC エンコーダ（プラットフォーム別実装）
if(WIN32)
    add_library(video_encoder STATIC src/platform/win/video_encoder_amf.cpp)
    target_include_directories(video_encoder PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/amf/amf/public/include)
    target_link_libraries(video_encoder PUBLIC vellum_core d3d11 dxgi)
elseif(APPLE)
    add_library(video_encoder STATIC src/platform/mac/video_encoder_vt.mm)
    target_include_directories(video_encoder PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_options(video_encoder PRIVATE -fobjc-arc)
    target_link_libraries(video_encoder PUBLIC
        vellum_core
        "-framework CoreFoundation"
        "-framework CoreMedia"
        "-framework CoreVideo"
        "-framework VideoToolbox")
    target_link_options(video_encoder PUBLIC -fobjc-link-runtime)
endif()
target_compile_options(video_encoder PRIVATE ${VELLUM_WARNINGS})

# サーバー本体（待ち受け〜RunSession のループ）。vellum-server（CLI / IPC）と GUI の両方から使う。
# OS 固有のソケット・タイマー・キャプチャ・音声は src/platform/<os>/ に閉じる
set(SERVER_RUNNER_SOURCES
    src/server_runner.cpp
    src/session_screen.cpp
    src/server.cpp
    src/frame_source.cpp
    src/discovery_responder.cpp
    src/ipc_protocol.cpp
    src/ipc_server.cpp)
if(WIN32)
    list(APPEND SERVER_RUNNER_SOURCES
        src/platform/win/net_socket_win.cpp
        src/platform/win/os_util_win.cpp
        src/platform/win/capture_source_win.cpp
        src/platform/win/audio_source_wasapi.cpp)
elseif(APPLE)
    list(APPEND SERVER_RUNNER_SOURCES
        src/platform/mac/net_socket_posix.cpp
        src/platform/mac/os_util_mac.mm
        src/platform/mac/capture_source_mac.mm
        src/platform/mac/audio_source_mac.mm)
endif()
add_library(server_runner STATIC ${SERVER_RUNNER_SOURCES})
target_include_directories(server_runner PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(server_runner PUBLIC vellum_core video_encoder)
if(WIN32)
    target_link_libraries(server_runner PUBLIC ws2_32 d3d11 dxgi windowsapp winmm ole32)
elseif(APPLE)
    set_source_files_properties(
        src/platform/mac/os_util_mac.mm
        src/platform/mac/capture_source_mac.mm
        src/platform/mac/audio_source_mac.mm
        PROPERTIES COMPILE_FLAGS "-fobjc-arc")
    target_link_libraries(server_runner PUBLIC
        "-framework Foundation"
        "-framework CoreGraphics"
        "-framework ColorSync"
        "-framework CoreMedia"
        "-framework CoreVideo"
        "-framework CoreAudio"
        "-framework ScreenCaptureKit"
        "-framework SystemConfiguration")
    target_link_options(server_runner PUBLIC -fobjc-link-runtime)
endif()
target_compile_options(server_runner PRIVATE ${VELLUM_WARNINGS})

add_executable(vellum-server src/main.cpp)
target_link_libraries(vellum-server PRIVATE server_runner)
target_compile_options(vellum-server PRIVATE ${VELLUM_WARNINGS})

# gui_core（設定ファイル・adb 出力の解析。OS 非依存）はテストから使うので、
# tests より先に add_subdirectory して gui_core ターゲットを用意しておく
add_subdirectory(gui)

enable_testing()
add_subdirectory(tests)
