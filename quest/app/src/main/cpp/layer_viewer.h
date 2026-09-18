#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "net_client.h"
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

    // ネットワークモード。net から config と保留タイルを取り出し、swapchain を config のサイズで
    // 用意したうえで、acquire したイメージに未適用のタイルだけを適用する。提出可能なら true。
    // 取り出しは swapchain イメージの acquire / wait の後（到着したタイルをこのフレームに乗せるため）
    bool PrepareNetFrame(NetClient* net, bool srgb);

    // ネットワークモードで xrEndFrame の直後に呼ぶ。submitted はこのフレームでレイヤーを提出したか。
    // 提出していれば、前回の報告以降に取り込んだタイルについて、受信から endMicros（xrEndFrame の後）と
    // displayMicros（predictedDisplayTime）までの遅延を net の統計へ渡す。
    // 時刻はどちらも CLOCK_MONOTONIC のマイクロ秒。displayMicros が無ければ hasDisplay を false にする
    void ReportNetLatency(NetClient* net, bool submitted, int64_t endMicros, bool hasDisplay,
                          int64_t displayMicros);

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
    // 静止画モードとネットワークモードを切り替える。前のモードの内容を捨てるため swapchain も作り直す
    void SetNetMode(bool netMode);
    // 受信タイルを netPixels_ に取り込み、世代を進める。適用したタイル数を返す
    size_t MergeNetTiles(const std::vector<NetTile>& tiles);
    // netPixels_ の一部を、acquire 済みのテクスチャへ glTexSubImage2D で貼る
    void UploadNetRegion(int x, int y, int width, int height);
    // 今の swapchain のイメージを acquire して wait する。失敗したら swapchain を捨てて false
    bool AcquireNetImage(uint32_t* index);
    bool ReleaseNetImage();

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
    // swapchain イメージごとに、どの画像を書き込み済みか（未書き込みは kNotUploaded）。静止画モード用
    std::vector<size_t> uploadedImage_;
    // 今フレームで提出するレイヤーの寸法（静止画なら画像、ネットワークなら config のサイズ）
    int layerWidth_ = 0;
    int layerHeight_ = 0;

    // ネットワークモード。
    // swapchain は複数のイメージを巡回するため、あるイメージが最後に提出された後に届いたタイルを
    // 覚えておかないと、そのイメージだけ古い内容が残って画面がちらつく。
    // そこで画面全体の CPU 側コピー（netPixels_）とタイルごとの更新世代（tileGeneration_）を持ち、
    // イメージごとの適用済み世代（imageGeneration_）より新しいタイルだけを acquire 後にまとめて貼る。
    // 世代 0 は「まだ一度も書いていないイメージ」を表し、その場合は画面全体を 1 回だけ貼る
    bool netMode_ = false;
    uint64_t netConfigSeq_ = 0;
    qvdp::ScreenConfig netConfig_;
    // 受信スレッドとの受け渡し用。毎フレーム使い回して、返したバッファを NetClient に再利用させる
    NetUpdate netUpdate_;
    std::vector<uint8_t> netPixels_;  // RGBA8、GL の行順（下から上）。未受信の領域は黒
    uint64_t netGeneration_ = 0;
    std::vector<uint64_t> tileGeneration_;
    std::vector<uint64_t> imageGeneration_;
    // 取り込んだがまだ提出を報告していないタイルの受信時刻（遅延の統計用）
    LatencyAccumulator netLatency_;

    // 作成に失敗した組み合わせ。毎フレーム作成を再試行してログが溢れないようにする
    int failedWidth_ = 0;
    int failedHeight_ = 0;
    int64_t failedFormat_ = 0;

    XrCompositionLayerCylinderKHR cylinder_{XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};
    XrCompositionLayerQuad quad_{XR_TYPE_COMPOSITION_LAYER_QUAD};
    XrCompositionLayerSettingsFB settings_{XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB};
};
