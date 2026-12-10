#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "discovery_protocol.h"
#include "screen_layout.h"
#include "ui_canvas.h"

// Quest 3S 空間 UI v2.0（英語＋アイコン中心、OS・GL・OpenXR 非依存）。
// 1. Unified Floating Dock（画面下部の統合ピルドック＋折りたたみ調整ドロワー）
// 2. Host Picker Card（未接続時・切替時の Win / Mac / USB ホスト選択カード）
// 3. Multi-Monitor Arc Arrangement & Per-Monitor Layout Key（フェーズ 9 S4〜S5）

namespace vellum::ui {

// --- 1. Host Picker Card ---

constexpr int kHostCardWidth = 768;
constexpr int kHostCardHeight = 520;
constexpr int kMaxHostCardRows = 5;

struct HostItem {
    std::string label;
    std::string address;
    int port = 9631;
    uint8_t osKind = qvdp::kOsKindUnknown;
    bool isUsb = false;
    bool isConnected = false;
};

struct HostPickerModel {
    std::vector<HostItem> hosts;
    std::string statusLine;
    bool searchingLan = false;
    bool hasError = false;
    int hoveredRow = -1;  // 0..hosts.size()-1, or kHostCardRecenterHit
};

constexpr int kHostCardHitNone = -1;
constexpr int kHostCardHitRecenter = 100;
constexpr int kHostCardHitClose = 101;

// u, v ∈ [0, 1]（左上 (0,0) → 右下 (1,1)）のヒットテスト
int HostPickerHitTest(const HostPickerModel& model, float u, float v);
void RenderHostPicker(const HostPickerModel& model, Canvas* canvas);

// --- 2. Unified Floating Dock ---

constexpr int kDockWidth = 960;
constexpr int kDockCompactHeight = 112;
constexpr int kDockExpandedHeight = 352;  // 上段調整ドロワー (228px) + 隙間 (12px) + メインバー (112px)

enum class DockControl {
    kNone = -1,
    kScreen0 = 0,
    kScreen1 = 1,
    kScreen2 = 2,
    kAlignArc = 3,
    kRecenter = 4,
    kToggleAdjust = 5,
    kToggleAudioMute = 6,
    kToggleHosts = 7,
    // 展開時の調整スライダー
    kSliderCurve = 10,
    kSliderSize = 11,
    kSliderDistance = 12,
    kToggleSharpen = 13,
};

struct DockModel {
    int screenCount = 1;
    int activeScreenIndex = 0;
    bool adjustExpanded = false;
    bool hostsOpen = false;
    bool audioMuted = false;
    bool connected = false;
    bool videoActive = false;
    bool hasError = false;
    std::string statusBadge;  // "HEVC" | "TILE" | "WAIT" | "ERR"
    ScreenLayout activeLayout;
    DockControl hovered = DockControl::kNone;
    DockControl active = DockControl::kNone;
};

int DockPixelHeight(bool expanded);
// u, v ∈ [0, 1] のヒットテスト。スライダーなら *sliderFrac に 0..1 を入れる
DockControl DockHitTest(const DockModel& model, float u, float v, float* sliderFrac = nullptr);
// ドック上の正規化 X 位置 u (0..1) からスライダーの 0..1 割合と値を計算する
float DockSliderFractionFromU(float u);
float DockSliderValueFromFraction(DockControl control, float fraction);
void RenderDock(const DockModel& model, Canvas* canvas);

// --- 3. Multi-Monitor Layout Helpers ---

// モニタの key から layouts/<fnv1a>.txt 用の安全なファイル名（拡張子含む）を作る
std::string LayoutFileNameForKey(const std::vector<uint8_t>& key);

// 既存画面群の左隣に小さめの初期配置を作る（セカンドモニタ用）
ScreenLayout ComputeAdjacentLayout(const std::vector<ScreenLayout>& existing,
                                   const ScreenLayout& base, const Vec3f& head,
                                   float mainAspect = 0.0f, float subAspect = 0.0f);

// サブ画面の推奨幅（度）を主画面と縦横比から計算する（縦長モニタでも高さが飛び出さない小さめサイズ）
float ComputeSecondaryAngleDeg(float mainAngleDeg, float mainAspect, float subAspect);

// 1〜3 画面を頭の前方へ弧状に整列させる。
// screen 0 を正面、screen 1 を左、screen 2 を右に配置し、距離は screen 0 に揃える。
// resetSecondarySize が true のとき、サブ画面（screen 1 以降）の大きさも小さめへ揃える。
void ArrangeScreensArc(std::vector<ScreenLayout>* layouts, const Posef& head,
                       const std::vector<float>& aspects = {}, bool resetSecondarySize = false);

}  // namespace vellum::ui
