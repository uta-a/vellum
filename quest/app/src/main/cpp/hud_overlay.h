#pragma once

#include <cstdint>
#include <vector>

#include "status_hud.h"
#include "xr_context.h"

// 接続状態の表示（HUD）。メインのシリンダー/quad レイヤーとは別の小さな quad レイヤー 1 枚として、
// 帯の色 + 短い ASCII テキストを出す（third_party/mini_font5x7.h）。
// 内容は CPU 側で 1 度だけラスタライズし（RenderPixels）、状態が変わらない限り
// 毎フレーム描き直したりアップロードし直したりはしない（swapchain のイメージごとに、
// アップロード済みの世代を imageGeneration_ で覚えておく。LayerViewer の静止画パスと同じ考え方）。
// EGL コンテキストが current のスレッド（android_main）から使うこと
class HudOverlay {
public:
    // session 生成後に呼ぶ。swapchain の作成に失敗しても致命的にはせず、以降 Visible/PrepareFrame は
    // 常に false を返す（HUD なしで動く）
    void Init(XrSession session);
    void Shutdown();

    // 表示する状態を渡す。前回と内容が変わっていれば、次の PrepareFrame で描き直す
    void SetState(const HudState& state);

    bool Visible() const { return swapchain_ != XR_NULL_HANDLE && state_.visible; }

    // 今フレームで提出するイメージを acquire/release し、必要なら再描画の内容をアップロードする。
    // 提出可能なら true
    bool PrepareFrame();

    // 距離 distance から見て一定の視野角になる帯の高さ（m）と、メインの画面の下端との隙間（m）。
    // main.cpp が screen_layout.h の AttachedQuadPose で置き場所を決めるのに使う
    static float HeightAt(float distance);
    static float GapAt(float distance);

    // PrepareFrame が true を返したフレームで呼ぶ。pose を中心に、距離 distance から見て一定の視野角になる
    // 大きさで置く
    const XrCompositionLayerBaseHeader* BuildLayer(XrSpace space, const XrPosef& pose, float distance);

private:
    static constexpr int kWidth = 512;
    static constexpr int kHeight = 64;

    void DestroySwapchain();
    // state_ の内容（帯の色 + テキスト）を pixels_ へラスタライズする
    void RenderPixels();

    XrSession session_ = XR_NULL_HANDLE;
    XrSwapchain swapchain_ = XR_NULL_HANDLE;
    std::vector<XrSwapchainImageOpenGLESKHR> images_;
    std::vector<uint64_t> imageGeneration_;  // スワップチェーンのイメージごとに、アップロード済みの世代

    HudState state_;
    uint64_t contentGeneration_ = 0;    // SetState で内容が変わるたびに増える
    std::vector<uint8_t> pixels_;       // RGBA8, GL の行順（下から上）。kWidth*kHeight*4 バイト

    XrCompositionLayerQuad quad_{XR_TYPE_COMPOSITION_LAYER_QUAD};
};
