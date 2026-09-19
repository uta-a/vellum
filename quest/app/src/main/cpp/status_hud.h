#pragma once

#include <cstdint>
#include <string>

// 接続状態の表示（HUD）に関する判定。GL にも OpenXR にも Android にも依存しないので、
// ホスト上の単体テスト（tests/）からそのまま呼べる。時刻はすべて CLOCK_MONOTONIC（= steady_clock）の
// マイクロ秒。フェーズ7（docs/tasks.md、自分用の最低限の UI）用

enum class HudKind {
    kStillImage,  // debug.vellum.host 未設定
    kConnecting,  // 接続試行中・再接続待ち
    kReceiving,   // video か tiles を受信中
    kError,       // 直近の切断理由
};

// HudState を決めるための入力。NetClient / LayerViewer の既存の情報からそのまま作れる
struct HudInput {
    bool hostConfigured = false;  // debug.vellum.host が空でない
    std::string host;
    int port = 0;
    bool connected = false;       // NetClient が接続済み（status kConnected）
    bool receivingVideo = false;  // 動画（hevc_frame）を表示中
    bool receivingTiles = false;  // タイル（tile_batch）を表示中（動画ではない）
    std::string lastError;        // 直近の切断理由。空なら無し
    // LAN 探索の問い合わせを出している（明示値が無く、まだつながっていない）。
    // 探索中は USB 側の接続失敗が続くのが普通なので、エラーより探索中の表示を優先する
    bool searchingLan = false;
};

struct HudState {
    HudKind kind = HudKind::kStillImage;
    std::string text;  // ASCII の短い 1 行
    uint8_t colorR = 0;
    uint8_t colorG = 0;
    uint8_t colorB = 0;
    bool visible = true;
};

// 受信中になってから非表示にするまでの時間
constexpr int64_t kHudHideAfterMicros = 3 * 1000 * 1000;

// input から種類・テキスト・色を決める（3 秒での非表示判定は含まない。それは HudTracker が行う）
HudState DescribeHudState(const HudInput& input);

// 3 秒での非表示と、状態が変わったときの再表示を管理する。
// 呼び出し側は一定間隔（main.cpp では params のポーリングと同じ 500ms）で Update を呼び、
// 返ってきた HudState.visible に従って描画・レイヤー提出の有無を決める
class HudTracker {
public:
    HudState Update(const HudInput& input, int64_t nowMicros);

private:
    HudKind lastKind_ = HudKind::kStillImage;
    bool hasLastKind_ = false;
    int64_t receivingSinceMicros_ = 0;
};
