cmake_minimum_required(VERSION 3.22.1)
project(vellum_server CXX C)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT WIN32)
    message(FATAL_ERROR "vellum-server targets Windows (Winsock2) only")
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
    src/address.cpp)
target_include_directories(vellum_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(vellum_core PUBLIC lz4)
target_compile_options(vellum_core PRIVATE ${VELLUM_WARNINGS})

add_executable(vellum-server
    src/main.cpp
    src/server.cpp
    src/frame_source.cpp
    src/capture_source.cpp)
# キャプチャは Windows.Graphics.Capture（C++/WinRT）。C++/WinRT は Windows SDK 同梱の
# ヘッダ（Include/<ver>/cppwinrt）を使うので NuGet は不要。co_await は使わず /std:c++17 のまま
target_link_libraries(vellum-server PRIVATE vellum_core ws2_32 d3d11 dxgi windowsapp winmm)
target_compile_options(vellum-server PRIVATE ${VELLUM_WARNINGS})

enable_testing()
add_subdirectory(tests)
