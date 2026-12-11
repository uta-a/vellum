# Quest 側の OS/OpenXR 非依存モジュールをホスト上で検証するための独立プロジェクト。
#
#   cmake -S quest/app/src/main/cpp/tests -B build/quest-tests
#   cmake --build build/quest-tests --config Release
#   ctest --test-dir build/quest-tests -C Release --output-on-failure
cmake_minimum_required(VERSION 3.22.1)
project(vellum_quest_tests CXX C)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(MSVC)
    add_compile_options(/utf-8)
endif()

set(VELLUM_CPP_DIR ${CMAKE_CURRENT_SOURCE_DIR}/..)
set(VELLUM_QUEST_INCLUDE_DIRS
    ${VELLUM_CPP_DIR}
    ${VELLUM_CPP_DIR}/xr
    ${VELLUM_CPP_DIR}/net
    ${VELLUM_CPP_DIR}/video
    ${VELLUM_CPP_DIR}/ui
    ${VELLUM_CPP_DIR}/audio)

add_library(lz4 STATIC ${VELLUM_CPP_DIR}/third_party/lz4.c)
target_include_directories(lz4 PUBLIC ${VELLUM_CPP_DIR})

add_library(vellum_net_protocol STATIC ${VELLUM_CPP_DIR}/net/net_protocol.cpp)
target_include_directories(vellum_net_protocol PUBLIC ${VELLUM_QUEST_INCLUDE_DIRS})
target_link_libraries(vellum_net_protocol PUBLIC lz4)

add_library(vellum_display_timing STATIC ${VELLUM_CPP_DIR}/video/display_timing.cpp)
target_include_directories(vellum_display_timing PUBLIC ${VELLUM_QUEST_INCLUDE_DIRS})

add_library(vellum_video_sync STATIC ${VELLUM_CPP_DIR}/video/video_sync.cpp)
target_include_directories(vellum_video_sync PUBLIC ${VELLUM_QUEST_INCLUDE_DIRS})

add_library(vellum_screen_layout STATIC ${VELLUM_CPP_DIR}/ui/screen_layout.cpp)
target_include_directories(vellum_screen_layout PUBLIC ${VELLUM_QUEST_INCLUDE_DIRS})

add_library(vellum_hand_tracking_logic STATIC ${VELLUM_CPP_DIR}/xr/hand_tracking_logic.cpp)
target_include_directories(vellum_hand_tracking_logic PUBLIC ${VELLUM_QUEST_INCLUDE_DIRS})
target_link_libraries(vellum_hand_tracking_logic PUBLIC vellum_screen_layout)

add_library(vellum_connection_store STATIC ${VELLUM_CPP_DIR}/net/connection_store.cpp)
target_include_directories(vellum_connection_store PUBLIC ${VELLUM_QUEST_INCLUDE_DIRS})

add_library(vellum_discovery_protocol STATIC ${VELLUM_CPP_DIR}/net/discovery_protocol.cpp)
target_include_directories(vellum_discovery_protocol PUBLIC ${VELLUM_QUEST_INCLUDE_DIRS})

add_library(vellum_spatial_ui STATIC
    ${VELLUM_CPP_DIR}/ui/ui_canvas.cpp
    ${VELLUM_CPP_DIR}/ui/spatial_ui.cpp)
target_include_directories(vellum_spatial_ui PUBLIC ${VELLUM_QUEST_INCLUDE_DIRS})
target_link_libraries(vellum_spatial_ui PUBLIC
    vellum_net_protocol
    vellum_screen_layout
    vellum_discovery_protocol)

enable_testing()

foreach(name test_net_protocol test_display_timing test_video_sync test_screen_layout
        test_connection_store test_discovery_protocol test_spatial_ui test_audio_ring
        test_hand_tracking)
    add_executable(${name} ${name}.cpp)
    target_link_libraries(${name} PRIVATE
        vellum_net_protocol
        vellum_display_timing
        vellum_video_sync
        vellum_screen_layout
        vellum_hand_tracking_logic
        vellum_connection_store
        vellum_discovery_protocol
        vellum_spatial_ui)
    add_test(NAME ${name} COMMAND ${name})
endforeach()
