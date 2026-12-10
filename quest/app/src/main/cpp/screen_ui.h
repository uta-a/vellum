#pragma once

#include <cstdint>
#include <vector>

#include "screen_layout.h"
#include "spatial_ui.h"
#include "xr_context.h"

// 画面操作 UI（docs/tasks.md フェーズ 8）の表示。操作バーとカーソルを、それぞれ小さな quad レイヤーとして出す。
// 判定・配置の計算は screen_layout.{h,cpp}、ここは CPU でのラスタライズとスワップチェーンへのアップロードだけ。
// EGL コンテキストが current のスレッド（android_main）から使うこと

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

// 内容が変わったときだけアップロードする GL_RGBA8 のスワップチェーン（hud_overlay.cpp と同じ考え方）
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

// 画面の上に出す操作バー（スライドバー 3 本とシャープニングのスイッチ）
class ControlBarOverlay {
public:
    void Init(XrSession session);
    void Shutdown();

    // 表示する値。表示上の値（丸めた値とつまみの位置）が前回と変わっていれば描き直す
    void SetContent(const ScreenLayout& layout, BarControl active, BarControl hovered);
    bool PrepareFrame();
    const XrCompositionLayerBaseHeader* BuildLayer(XrSpace space, const BarGeometry& bar);

private:
    struct Content {
        int curve100 = -1;
        int angle = -1;
        int distance10 = -1;
        int sharpen = -1;
        int knob[3] = {-1, -1, -1};
        int active = -2;
        int hovered = -2;
        bool operator==(const Content& other) const;
    };

    void Render();

    OverlaySwapchain swapchain_;
    Content content_;
    uint64_t generation_ = 0;
    std::vector<uint8_t> pixels_;
    XrCompositionLayerQuad quad_{XR_TYPE_COMPOSITION_LAYER_QUAD};
};

// 画面の下に出す統合フローティングドック（vellum 2.0 空間 UI）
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

// レイの当たり位置に出す点（左右の手で 2 つ）
class CursorOverlay {
public:
    void Init(XrSession session);
    void Shutdown();
    bool PrepareFrame();
    // hand は 0（左）か 1（右）
    const XrCompositionLayerBaseHeader* BuildLayer(int hand, XrSpace space, const CursorInfo& cursor);

private:
    OverlaySwapchain swapchain_;
    std::vector<uint8_t> pixels_;
    XrCompositionLayerQuad quads_[2] = {{XR_TYPE_COMPOSITION_LAYER_QUAD}, {XR_TYPE_COMPOSITION_LAYER_QUAD}};
};
