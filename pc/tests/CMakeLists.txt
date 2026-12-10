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

# ハードウェア HEVC エンコーダが利用できない環境（CI 等）では 77 (SKIP) を返す
add_executable(test_video_encoder test_video_encoder.cpp)
target_link_libraries(test_video_encoder PRIVATE video_encoder)
add_test(NAME test_video_encoder COMMAND test_video_encoder)
set_tests_properties(test_video_encoder PROPERTIES SKIP_RETURN_CODE 77)
