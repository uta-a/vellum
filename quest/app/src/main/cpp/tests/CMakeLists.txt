# Quest 側のパケット解析（net_protocol）と表示タイミングの計算（display_timing）を
# ホストで動かして検証するための独立プロジェクト。
# APK 側の ../CMakeLists.txt からは参照しないので、Gradle のビルドには影響しない。
#
#   cmake -S quest/app/src/main/cpp/tests -B <build dir>
#   cmake --build <build dir>
#   ctest --test-dir <build dir> --output-on-failure
cmake_minimum_required(VERSION 3.22.1)
project(vellum_quest_tests CXX C)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(MSVC)
    # ソースは UTF-8（コメントが日本語）。/utf-8 がないと MSVC が既定のコードページで読む
    add_compile_options(/utf-8)
endif()

set(VELLUM_CPP_DIR ${CMAKE_CURRENT_SOURCE_DIR}/..)

add_library(lz4 STATIC ${VELLUM_CPP_DIR}/third_party/lz4.c)
target_include_directories(lz4 PUBLIC ${VELLUM_CPP_DIR})

# net_protocol はソケットにも Android にも依存しないので、そのままホストでビルドできる
add_library(vellum_net_protocol STATIC ${VELLUM_CPP_DIR}/net_protocol.cpp)
target_include_directories(vellum_net_protocol PUBLIC ${VELLUM_CPP_DIR})
target_link_libraries(vellum_net_protocol PUBLIC lz4)

# display_timing（リフレッシュレートの選択と遅延の集計）も GL / OpenXR に依存しない
add_library(vellum_display_timing STATIC ${VELLUM_CPP_DIR}/display_timing.cpp)
target_include_directories(vellum_display_timing PUBLIC ${VELLUM_CPP_DIR})

# video_sync（動画モードの IDR 待ち・keyframe_req の送信間隔判定）も GL / OpenXR / AMediaCodec に依存しない
add_library(vellum_video_sync STATIC ${VELLUM_CPP_DIR}/video_sync.cpp)
target_include_directories(vellum_video_sync PUBLIC ${VELLUM_CPP_DIR})

# status_hud（接続状態表示の判定）も GL / OpenXR / Android に依存しない
add_library(vellum_status_hud STATIC ${VELLUM_CPP_DIR}/status_hud.cpp)
target_include_directories(vellum_status_hud PUBLIC ${VELLUM_CPP_DIR})

# screen_layout（画面の配置・レイでの操作・保存形式）も GL / OpenXR / Android に依存しない
add_library(vellum_screen_layout STATIC ${VELLUM_CPP_DIR}/screen_layout.cpp)
target_include_directories(vellum_screen_layout PUBLIC ${VELLUM_CPP_DIR})

# connection_store（接続先の決め方と connection.txt の保存形式）も Android に依存しない
add_library(vellum_connection_store STATIC ${VELLUM_CPP_DIR}/connection_store.cpp)
target_include_directories(vellum_connection_store PUBLIC ${VELLUM_CPP_DIR})

# discovery_protocol（LAN 探索の形式）もソケットにも Android にも依存しない
add_library(vellum_discovery_protocol STATIC ${VELLUM_CPP_DIR}/discovery_protocol.cpp)
target_include_directories(vellum_discovery_protocol PUBLIC ${VELLUM_CPP_DIR})

# ui_canvas / spatial_ui（Quest 3S 空間 UI v2.0）も GL / OpenXR / Android に依存しない
add_library(vellum_spatial_ui STATIC ${VELLUM_CPP_DIR}/ui_canvas.cpp ${VELLUM_CPP_DIR}/spatial_ui.cpp)
target_include_directories(vellum_spatial_ui PUBLIC ${VELLUM_CPP_DIR})
target_link_libraries(vellum_spatial_ui PUBLIC vellum_net_protocol vellum_screen_layout vellum_discovery_protocol)

enable_testing()

# テストフレームワークは使わない。assert が落ちなければ成功（Release でも assert を有効にする）
foreach(name test_net_protocol test_display_timing test_video_sync test_status_hud test_screen_layout
        test_connection_store test_discovery_protocol test_spatial_ui test_audio_ring)
    add_executable(${name} ${name}.cpp)
    target_link_libraries(${name} PRIVATE vellum_net_protocol vellum_display_timing vellum_video_sync
                          vellum_status_hud vellum_screen_layout vellum_connection_store
                          vellum_discovery_protocol vellum_spatial_ui)
    add_test(NAME ${name} COMMAND ${name})
endforeach()
