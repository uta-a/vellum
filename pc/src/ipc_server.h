#pragma once

// vellum-server --ipc の実行ループ（stdin/stdout NDJSON RPC）。
// Desktop UI（Tauri v2 等）から起動され、ServerRunner のライフサイクルと
// モニタ一覧・1秒ごとの統計・ログイベントを構造化 JSON でやり取りする。

namespace qvdp::ipc {

// stdin が EOF になるか shutdown コマンドを受けるまでループし、終了コードを返す
int RunIpcLoop();

}  // namespace qvdp::ipc
