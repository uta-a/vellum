#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "frame_source.h"
#include "server_runner.h"

// Desktop UI（Tauri v2）と C++ エンジン（vellum-server --ipc）の間の NDJSON（1 行 1 JSON）
// 制御プロトコル（docs/redesign-spec.md）。OS 非依存なので pc/tests から単体テストできる。

namespace qvdp::ipc {

enum class CommandKind {
    kInvalid,
    kPing,
    kListMonitors,
    kStart,
    kStop,
    kGetStats,
    kShutdown,
};

struct Command {
    int64_t id = 0;
    CommandKind kind = CommandKind::kInvalid;
    // kStart 用の設定
    ServerConfig startConfig;
};

// JSON 文字列値として安全にエスケープする（周囲のダブルクォートを含む）
std::string JsonString(const std::string& s);

// 1 行の JSON コマンドをパースする。失敗時は false を返し *error に理由を入れる
bool ParseCommandLine(const std::string& line, Command* out, std::string* error);

// レスポンス JSON（末尾に改行なし）を組み立てる
std::string FormatOkResponse(int64_t id, const std::string& dataJson = "");
std::string FormatErrorResponse(int64_t id, const std::string& message);

// 構造化データのシリアライズ（末尾に改行なし）
std::string FormatHostInfoData(const std::string& osName, const std::string& hostName);
std::string FormatMonitorsData(const std::vector<MonitorInfo>& monitors);
std::string FormatStatsData(const ServerRunnerStats& stats);

// イベント JSON（末尾に改行なし）
std::string FormatReadyEvent(const std::string& osName, const std::string& hostName);
std::string FormatStateEvent(bool running, bool connected, bool sourceFailed);
std::string FormatStatsEvent(const ServerRunnerStats& stats);
std::string FormatLogEvent(const std::string& level, const std::string& line);

}  // namespace qvdp::ipc
