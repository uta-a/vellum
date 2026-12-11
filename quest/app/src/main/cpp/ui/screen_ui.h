#pragma once

#include <cstdint>
#include <vector>

#include "screen_layout.h"
#include "spatial_ui.h"
#include "xr_context.h"

// 画面操作 UI（Vellum 2.0 空間 UI）の表示。フローティングドック・ホスト選択カード・カーソルを
// quad レイヤーとして出す。EGL コンテキストが current のスレッド（android_main）から使うこと

inline XrPosef ToXrPose(const Posef& pose) {
    XrPosef result{};
    result.orientation = {pose.orientation.x, pose.orientation.y, pose.orientation.z, pose.orientation.w};
    result.position = {pose.position.x, pose.position.y, pose.position.z};
    return result;
}

inline Posef FromXrPose(const XrPosef& pose) {
    Posef result;
    result.orientation = {pose.orientation.x, pose.orientation.y, pose.orientation.z, pose.orientation.w};
    result.position = {pose.position.x, pose.position.y, pose.position.z};
    return result;
}

// 内容が変わったときだけアップロードする GL_RGBA8 のスワップチェーン
class OverlaySwapchain {
public:
    // 作成に失敗しても致命的にはせず、以降 Valid/PrepareFrame は false を返す
    bool Init(XrSession session, int width, int height, const char* name);
    void Shutdown();
    bool Valid() const { return swapchain_ != XR_NULL_HANDLE; }

    // 今フレームで提出するイメージを acquire/release し、そのイメージが generation の内容でなければ
    // pixels（RGBA8、GL の行順）をアップロードする。提出可能なら true
    bool PrepareFrame(const std::vector<uint8_t>& pixels, uint64_t generation);
    XrSwapchainSubImage SubImage() const;

private:
    void Destroy();

    const char* name_ = "overlay";
    int width_ = 0;
    int height_ = 0;
    XrSwapchain swapchain_ = XR_NULL_HANDLE;
    std::vector<XrSwapchainImageOpenGLESKHR> images_;
    std::vector<uint64_t> imageGeneration_;
};

// 画面の下に出す統合フローティングドック（Vellum 2.0 空間 UI）
class SpatialDockOverlay {
public:
    void Init(XrSession session);
    void Shutdown();

    void SetModel(const vellum::ui::DockModel& model);
    bool PrepareFrame();
    const XrCompositionLayerBaseHeader* BuildLayer(XrSpace space, const BarGeometry& geom);

private:
    OverlaySwapchain compactSwapchain_;
    OverlaySwapchain expandedSwapchain_;
    vellum::ui::Canvas compactCanvas_{vellum::ui::kDockWidth, vellum::ui::kDockCompactHeight};
    vellum::ui::Canvas expandedCanvas_{vellum::ui::kDockWidth, vellum::ui::kDockExpandedHeight};
    bool expanded_ = false;
    uint64_t generation_ = 0;
    uint64_t lastHash_ = 0;
    XrCompositionLayerQuad quad_{XR_TYPE_COMPOSITION_LAYER_QUAD};
};

// 未接続時・ホスト切替時に出すフローティングカード（Win / Mac / USB 選択）
class HostPickerOverlay {
public:
    void Init(XrSession session);
    void Shutdown();

    void SetModel(const vellum::ui::HostPickerModel& model);
    bool PrepareFrame();
    const XrCompositionLayerBaseHeader* BuildLayer(XrSpace space, const BarGeometry& geom);

private:
    OverlaySwapchain swapchain_;
    vellum::ui::Canvas canvas_{vellum::ui::kHostCardWidth, vellum::ui::kHostCardHeight};
    uint64_t generation_ = 0;
    uint64_t lastHash_ = 0;
    XrCompositionLayerQuad quad_{XR_TYPE_COMPOSITION_LAYER_QUAD};
};

// レイの当たり位置に出す点（左右の手で 2 つ）。ピンチ / トリガー押下中は見た目を切り替える
class CursorOverlay {
public:
    void Init(XrSession session);
    void Shutdown();
    bool PrepareFrame(bool needNormal, bool needPressed);
    // hand は 0（左）か 1（右）
    const XrCompositionLayerBaseHeader* BuildLayer(int hand, XrSpace space, const CursorInfo& cursor);

private:
    OverlaySwapchain swapchain_;
    OverlaySwapchain pressedSwapchain_;
    std::vector<uint8_t> pixels_;
    std::vector<uint8_t> pressedPixels_;
    bool normalReady_ = false;
    bool pressedReady_ = false;
    XrCompositionLayerQuad quads_[2] = {{XR_TYPE_COMPOSITION_LAYER_QUAD}, {XR_TYPE_COMPOSITION_LAYER_QUAD}};
};
