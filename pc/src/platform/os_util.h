#pragma once

#include <cstdint>
#include <string>

// OS 固有の小さなユーティリティ（高分解能タイマー/QoS・ホスト名・OS 種別）。
// Windows 実装は platform/win/os_util_win.cpp、macOS 実装は platform/mac/os_util_mac.mm に置く。

namespace qvdp {

// QVDD レスポンスの reserved[0] に載せる OS 種別（docs/redesign-spec.md）。
// 旧クライアントは reserved を無視するため後方互換を保つ
constexpr uint8_t kOsKindUnknown = 0;
constexpr uint8_t kOsKindWindows = 1;
constexpr uint8_t kOsKindMacOS = 2;

// フレーム送信ループのジッタを抑えるための OS タイマー精度設定。
// BeginHighResTimer が true を返したときだけ終了時に EndHighResTimer を呼ぶ
bool BeginHighResTimer();
void EndHighResTimer();

// このマシンのコンピューター名（DNS ホスト名）を UTF-8 で返す。取れなければ空
std::string LocalComputerName();

// 実行中ホストの OS 種別（kOsKindWindows / kOsKindMacOS）
uint8_t LocalOsKind();

}  // namespace qvdp
