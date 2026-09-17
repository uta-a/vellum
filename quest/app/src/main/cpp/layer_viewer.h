#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "xr_context.h"

// レイヤーの形状・品質設定
struct LayerOptions {
    bool useCylinder = true;       // false なら quad
    float centralAngleRad = 0.0f;  // シリンダーの中心角。quad では同じ水平視野角になる幅に換算する
    float radius = 2.0f;           // シリンダー半径 / quad までの距離（m）
    bool useLayerSettings = false; // XrCompositionLayerSettingsFB を next に付けるか
    int qualityFlags = 0;          // bit0 SHARPENING, bit1 NORMAL_SUPER_SAMPLING
};

// 頭部 pose から位置と yaw だけを残した pose を作る（pitch/roll は捨てる）
XrPosef MakeYawOnlyPose(const XrPosef& head, float* yawDeg);

// PNG の一覧を持ち、表示中の 1 枚だけをデコードして 1 本の swapchain に載せ、コンポジションレイヤーとして提出する
class LayerViewer {
public:
    // EGL コンテキストが current のスレッドで、session 生成後に呼ぶ
    void Init(XrSession session, uint32_t maxWidth, uint32_t maxHeight);

    // Init の後に呼ぶ。dir 直下の *.png をファイル名順に列挙し、寸法だけを読む
    // （maxSwapchainImage を超えるものは除外）。1 枚も無ければテストパターンを使う。
    // dir が nullptr ならテストパターンだけを使う
    void LoadImages(const char* dir);
    void Shutdown();

    size_t ImageCount() const { return images_.size(); }
    const std::string& ImageName(size_t index) const { return images_[index].name; }
    int ImageWidth(size_t index) const { return images_[index].width; }
    int ImageHeight(size_t index) const { return images_[index].height; }

    // 指定画像・フォーマットの swapchain を用意し、今フレームで提出するイメージを acquire/release する。
    // 提出可能なら true
    bool PrepareFrame(size_t imageIndex, bool srgb);

    // PrepareFrame が true を返したフレームで呼ぶ。戻り値は次の PrepareFrame/BuildLayer まで有効
    const XrCompositionLayerBaseHeader* BuildLayer(XrSpace space, const XrPosef& center,
                                                   const LayerOptions& options);

private:
    struct Image {
        std::string name;
        std::string path;  // 空ならテストパターン
        int width = 0;
        int height = 0;
    };

    static std::vector<uint8_t> MakeTestPattern(int width, int height);
    // images_[index] を decoded_ に展開する（既に展開済みなら何もしない）
    bool EnsureDecoded(size_t index);
    bool CreateSwapchain(int width, int height, int64_t format);
    void DestroySwapchain();

    std::vector<Image> images_;
    // 表示中の画像のピクセル（RGBA8、行は下から上の順 = GL のテクスチャ行順）。切替時に前の画像は解放する
    std::vector<uint8_t> decoded_;
    size_t decodedIndex_ = static_cast<size_t>(-1);
    // デコードに失敗した画像。毎フレーム再試行してログが溢れないようにする
    size_t decodeFailedIndex_ = static_cast<size_t>(-1);
    XrSession session_ = XR_NULL_HANDLE;
    uint32_t maxWidth_ = 0;
    uint32_t maxHeight_ = 0;

    XrSwapchain swapchain_ = XR_NULL_HANDLE;
    int swapchainWidth_ = 0;
    int swapchainHeight_ = 0;
    int64_t swapchainFormat_ = 0;
    std::vector<XrSwapchainImageOpenGLESKHR> swapchainImages_;
    // swapchain イメージごとに、どの画像を書き込み済みか（未書き込みは kNotUploaded）
    std::vector<size_t> uploadedImage_;
    size_t currentImage_ = 0;

    // 作成に失敗した組み合わせ。毎フレーム作成を再試行してログが溢れないようにする
    int failedWidth_ = 0;
    int failedHeight_ = 0;
    int64_t failedFormat_ = 0;

    XrCompositionLayerCylinderKHR cylinder_{XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};
    XrCompositionLayerQuad quad_{XR_TYPE_COMPOSITION_LAYER_QUAD};
    XrCompositionLayerSettingsFB settings_{XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB};
};
