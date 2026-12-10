#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "net_client.h"
#include "xr_context.h"

class VideoDecoder;

// レイヤーの形状・品質設定（形状は screen_layout.h の ComputeLayerShape の結果をそのまま渡す）
struct LayerOptions {
    bool useCylinder = true;       // false なら quad
    XrPosef pose{};                // シリンダー: 軸上の点（-Z に radius で画面中心）/ quad: 画面中心
    float centralAngleRad = 0.0f;  // シリンダーの中心角
    float radius = 2.0f;           // シリンダー半径（m）
    float quadWidth = 1.0f;        // quad の幅（m）。高さは画像の縦横比から決める
    bool useLayerSettings = false; // XrCompositionLayerSettingsFB を next に付けるか
    int qualityFlags = 0;          // bit0 SHARPENING, bit1 NORMAL_SUPER_SAMPLING
};

// 頭部 pose から位置と yaw・pitch だけを残した pose を作る（roll は捨てる。画面は傾けない）
XrPosef MakeYawPitchPose(const XrPosef& head, float* yawDeg, float* pitchDeg);

// q で v を回転する
XrVector3f RotateVector(const XrQuaternionf& q, const XrVector3f& v);

// a の後に b を回す合成（a * b）
XrQuaternionf MultiplyQuaternion(const XrQuaternionf& a, const XrQuaternionf& b);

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
    //
    // videoDecoder が非 null なら、その出力（OES テクスチャ）を drain し、新しい動画フレームが
    // 取り込めたら以降は config が変わるまで動画表示に固定する（tile_batch の適用はしなくなる）。
    // nullptr なら常にタイル表示（デコーダ未準備・debug.vellum.video=0 など）
    bool PrepareNetFrame(NetClient* net, VideoDecoder* videoDecoder, bool srgb, uint32_t screenId = 0);

    // debug.vellum.probe=x,y の反映。空・不正な値なら無効（何もしない）にする
    void SetProbe(const std::string& spec);

    // 状態表示（HUD）用。ネットワークモードで、今表示しているのが動画（tile_batch ではなく hevc_frame）か
    bool NetVideoActive() const { return netMode_ && videoActive_; }

    // ネットワークモードで xrEndFrame の直後に呼ぶ。submitted はこのフレームでレイヤーを提出したか。
    // 提出していれば、前回の報告以降に取り込んだタイル・動画フレームについて、受信から
    // endMicros（xrEndFrame の後）と displayMicros（predictedDisplayTime）までの遅延を net の統計へ渡す
    // （タイルは latency_end/latency_display、動画フレームは vlatency_end/vlatency_display になる）。
    // 時刻はどちらも CLOCK_MONOTONIC のマイクロ秒。displayMicros が無ければ hasDisplay を false にする
    void ReportNetLatency(NetClient* net, bool submitted, int64_t endMicros, bool hasDisplay,
                          int64_t displayMicros);

    // PrepareFrame が true を返したフレームで呼ぶ。戻り値は次の PrepareFrame/BuildLayer まで有効
    const XrCompositionLayerBaseHeader* BuildLayer(XrSpace space, const LayerOptions& options);

    // 直前の PrepareFrame/PrepareNetFrame で用意したレイヤーの縦横比（幅 / 高さ）。まだ無ければ 0
    float AspectRatio() const {
        return layerHeight_ > 0 ? static_cast<float>(layerWidth_) / static_cast<float>(layerHeight_) : 0.0f;
    }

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

    // 動画シェーダ（外部 OES テクスチャ → FBO 経由でスワップチェーンのイメージ）を用意する
    bool EnsureVideoProgram();
    // videoDecoder の出力をすべて drain し、新しいフレームを取り込めたら true
    // （GetTransformMatrix / OesTexture は最後に取り込んだフレームのものになる）。
    // デコーダがエラーを返したら Reset して net にも伝える（IDR 待ち・keyframe_req は net 側の責務）
    bool DrainVideoDecoder(NetClient* net, VideoDecoder* videoDecoder, uint32_t screenId,
                           int64_t* receivedMicros, int64_t* decodeMicros);
    // OES テクスチャを acquire 済みの index 番目のスワップチェーンイメージへ描く
    bool DrawVideoFrame(VideoDecoder* videoDecoder, uint32_t index);
    // debug.vellum.probe が有効なら、1 秒に 1 回 index 番目のイメージの 1 画素を glReadPixels でログに出す
    void MaybeProbePixel(uint32_t index);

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

    // 動画表示。「動画を一度受けたら、config が変わるまで動画を表示」（docs/tasks.md フェーズ4 段階1）。
    // config が変わるたびに false へ戻す（SetNetMode の config 切替と同じ箇所）。
    // タイル → 動画へ切り替わった最初のフレームで imageGeneration_ を作り直し（動画は tile_batch とは
    // 別の内容なので、以前タイルを適用済みだったイメージにも動画を描き直す必要がある）、
    // 以降は netGeneration_ / imageGeneration_ をそのまま動画にも使い回す。
    // PC がエンコーダ故障などで可逆へ戻ったときは tile_batch を送ってくる（docs/protocol.md
    // 同期規則: 戻るときは全タイルを送る）ので、動画表示中に tiles を受けたら false に戻す
    bool videoActive_ = false;
    // 取り込んだがまだ提出を報告していない動画フレームの受信時刻（遅延の統計用）
    LatencyAccumulator videoLatency_;

    // 動画シェーダ・FBO。EnsureVideoProgram で 1 度だけ用意する
    uint32_t videoProgram_ = 0;
    int32_t videoMatrixLoc_ = -1;
    int32_t videoDecodeSrgbLoc_ = -1;
    int32_t videoTexLoc_ = -1;
    uint32_t videoFbo_ = 0;
    bool videoProgramFailed_ = false;
    // GL_EXT_sRGB_write_control（GL_FRAMEBUFFER_SRGB_EXT の enable/disable）が使えるか。
    // 使えない sRGB スワップチェーンではシェーダ側で sRGB→linear を先に戻す
    bool hasSrgbWriteControl_ = false;

    // debug.vellum.probe=x,y。無効なら負
    int probeX_ = -1;
    int probeY_ = -1;
    int64_t nextProbeMicros_ = 0;

    // 作成に失敗した組み合わせ。毎フレーム作成を再試行してログが溢れないようにする
    int failedWidth_ = 0;
    int failedHeight_ = 0;
    int64_t failedFormat_ = 0;

    XrCompositionLayerCylinderKHR cylinder_{XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};
    XrCompositionLayerQuad quad_{XR_TYPE_COMPOSITION_LAYER_QUAD};
    XrCompositionLayerSettingsFB settings_{XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB};
};
