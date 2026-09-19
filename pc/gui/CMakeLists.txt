# gui_core: 設定ファイル・adb 出力の解析など、OS に依存しない部分。pc/tests から単体テストする
add_library(gui_core STATIC gui_core.cpp)
target_include_directories(gui_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(gui_core PRIVATE ${VELLUM_WARNINGS})

# vellum: Windows の GUI アプリ（/SUBSYSTEM:WINDOWS）。server_runner（サーバー本体・
# ListMonitors）と gui_core（設定・adb 出力の解析）を使う。adb の起動、ファイル I/O、
# ウィンドウ・トレイまわりは main_window.cpp に閉じる（Win32 専用でテストしない）
add_executable(vellum WIN32
    main_window.cpp
    app.rc)
target_link_libraries(vellum PRIVATE server_runner gui_core comctl32 shell32 iphlpapi)
target_compile_options(vellum PRIVATE ${VELLUM_WARNINGS})
# Unicode ビルド（WinMain/CreateWindowW 等）
target_compile_definitions(vellum PRIVATE UNICODE _UNICODE)
# app.rc に埋め込んだマニフェスト（コモンコントロール v6 + PerMonitorV2）と、リンカが既定で
# 生成するマニフェストが両方 resource ID 1 になって衝突するので、リンカ側の生成を止める
if(MSVC)
    target_link_options(vellum PRIVATE /MANIFEST:NO)
endif()
