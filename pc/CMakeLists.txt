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

# LZ4 v1.10.0（third_party/lz4/lz4.{c,h} を直接ビルド）
add_library(lz4 STATIC third_party/lz4/lz4.c)
target_include_directories(lz4 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

# 自分で書いたコードにだけ厳しめの警告を付ける（third_party は対象外）
if(MSVC)
    set(VELLUM_WARNINGS /W4)
else()
    set(VELLUM_WARNINGS -Wall -Wextra)
endif()

set(VELLUM_PC_INCLUDE_DIRS
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ipc
    ${CMAKE_CURRENT_SOURCE_DIR}/src/server)

# プロトコル・タイル・Annex-B・動画セッション管理（OS 非依存コア）
add_library(vellum_core STATIC
    src/core/protocol.cpp
    src/core/tiles.cpp
    src/core/encoder.cpp
    src/core/address.cpp
    src/core/annexb.cpp
    src/core/video_session.cpp
    src/core/discovery.cpp
    src/core/multi_screen.cpp)
target_include_directories(vellum_core PUBLIC ${VELLUM_PC_INCLUDE_DIRS})
target_link_libraries(vellum_core PUBLIC lz4)
target_compile_options(vellum_core PRIVATE ${VELLUM_WARNINGS})

# ハードウェア HEVC エンコーダ（プラットフォーム別実装）
if(WIN32)
    add_library(video_encoder STATIC src/platform/win/video_encoder_amf.cpp)
    target_include_directories(video_encoder PUBLIC
        ${VELLUM_PC_INCLUDE_DIRS}
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/amf/amf/public/include)
    target_link_libraries(video_encoder PUBLIC vellum_core d3d11 dxgi)
elseif(APPLE)
    add_library(video_encoder STATIC src/platform/mac/video_encoder_vt.mm)
    target_include_directories(video_encoder PUBLIC ${VELLUM_PC_INCLUDE_DIRS})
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

# サーバー本体・IPC・OS 固有実装（Windows / macOS）
set(SERVER_RUNNER_SOURCES
    src/server/server_runner.cpp
    src/server/session_screen.cpp
    src/server/server.cpp
    src/server/frame_source.cpp
    src/server/discovery_responder.cpp
    src/ipc/ipc_protocol.cpp
    src/ipc/ipc_server.cpp)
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
target_include_directories(server_runner PUBLIC ${VELLUM_PC_INCLUDE_DIRS})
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

enable_testing()
add_subdirectory(tests)
