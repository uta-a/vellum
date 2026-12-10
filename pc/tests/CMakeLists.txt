# テストフレームワークは使わない。assert が落ちなければ成功（Release でも assert を有効にする）
foreach(name test_protocol test_tiles test_encoder test_address test_annexb test_video_session
        test_discovery test_multi_screen)
    add_executable(${name} ${name}.cpp)
    target_link_libraries(${name} PRIVATE vellum_core)
    add_test(NAME ${name} COMMAND ${name})
endforeach()

# LAN 探索の UDP 往復（127.0.0.1 の空きポートだけを使い、LAN へは送らない）
add_executable(test_discovery_responder test_discovery_responder.cpp)
target_link_libraries(test_discovery_responder PRIVATE server_runner)
target_compile_options(test_discovery_responder PRIVATE ${VELLUM_WARNINGS})
add_test(NAME test_discovery_responder COMMAND test_discovery_responder)

# Engine IPC（NDJSON コマンドパース・JSON レスポンス/イベント整形）
add_executable(test_ipc_protocol test_ipc_protocol.cpp)
target_link_libraries(test_ipc_protocol PRIVATE server_runner)
target_compile_options(test_ipc_protocol PRIVATE ${VELLUM_WARNINGS})
add_test(NAME test_ipc_protocol COMMAND test_ipc_protocol)

# vellum（GUI）の OS 非依存ロジック（設定ファイル・adb 出力の解析・Quest 選択）
add_executable(test_gui_core test_gui_core.cpp)
target_link_libraries(test_gui_core PRIVATE gui_core)
add_test(NAME test_gui_core COMMAND test_gui_core)

# AMF ランタイム（amfrt64.dll）が無い・初期化できない環境では 77 を返して終了する。
# CTest にはその戻り値を SKIP として扱わせる（AMD の GPU・ドライバがない CI やマシンでも
# ビルドは通り、実機（RX 7800 XT 等）だけ実際にエンコードして確認できる）
add_executable(test_video_encoder test_video_encoder.cpp)
target_link_libraries(test_video_encoder PRIVATE video_encoder)
add_test(NAME test_video_encoder COMMAND test_video_encoder)
set_tests_properties(test_video_encoder PROPERTIES SKIP_RETURN_CODE 77)
