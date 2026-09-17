# テストフレームワークは使わない。assert が落ちなければ成功（Release でも assert を有効にする）
foreach(name test_protocol test_tiles test_encoder)
    add_executable(${name} ${name}.cpp)
    target_link_libraries(${name} PRIVATE vellum_core)
    add_test(NAME ${name} COMMAND ${name})
endforeach()
