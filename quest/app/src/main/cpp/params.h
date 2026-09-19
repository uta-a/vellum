#pragma once

#include <string>

#include "xr_context.h"

// debug.vellum.host が未設定のときの接続先（USB の adb reverse で PC につながる）
constexpr const char* kDefaultHost = "127.0.0.1";

// 実行時パラメータ。`adb shell setprop debug.vellum.<name> <value>` で変更する
struct Params {
    float angleDeg = 70.0f;      // debug.vellum.angle    centralAngle（度）
    float radius = 20.0f;        // debug.vellum.radius   m
    int srgb = 1;                // debug.vellum.srgb     1: GL_SRGB8_ALPHA8 / 0: GL_RGBA8
    int flags = 1;               // debug.vellum.flags    bit0 SHARPENING, bit1 NORMAL_SUPER_SAMPLING
    int image = 0;               // debug.vellum.image    画像 index
    int quad = 0;                // debug.vellum.quad     1: quad レイヤーで表示
    std::string recenter = "0";  // debug.vellum.recenter 値が変わったら再センタリング
    std::string host;            // debug.vellum.host     QVDP サーバー。未設定なら kDefaultHost、"none" で静止画モード（空）
    int port = 9631;             // debug.vellum.port     QVDP サーバーのポート
    int refresh = 0;             // debug.vellum.refresh  表示リフレッシュレート（Hz）。0 なら対応する最大
    std::string decoder;         // debug.vellum.decoder  HEVC デコーダ名。空なら既定（AMediaCodec_createDecoderByType）
    int video = 1;               // debug.vellum.video    0 で動画デコード能力なしを宣言する（A/B 比較用）
    std::string probe;           // debug.vellum.probe    "x,y"。1 秒に 1 回その画素をログに出す（既定は空 = 無効）

    bool operator==(const Params& other) const;
    bool operator!=(const Params& other) const { return !(*this == other); }
};

// debug.vellum.* を読む。未設定・解釈できない値は既定値を使う
Params ReadParams();

// 右コントローラーの A/B ボタンで画像を送り、左コントローラーの X ボタンで再センタリングする
// （/interaction_profiles/oculus/touch_controller）
class ControllerInput {
public:
    // session 生成後、最初の xrSyncActions より前に 1 回呼ぶ
    bool Init(XrInstance instance, XrSession session);
    void Shutdown();

    // FOCUSED のときだけ入力を同期し、A の押下で +1、B の押下で -1 を返す。
    // recenterPressed が非 null なら、左 X ボタンが押されたか（debug.vellum.recenter と同じ
    // 再センタリングを起こす用）を返す
    int PollImageStep(XrSessionState sessionState, bool* recenterPressed = nullptr);

private:
    bool WasPressed(XrAction action) const;

    XrInstance instance_ = XR_NULL_HANDLE;
    XrSession session_ = XR_NULL_HANDLE;
    XrActionSet actionSet_ = XR_NULL_HANDLE;
    XrAction nextImage_ = XR_NULL_HANDLE;
    XrAction prevImage_ = XR_NULL_HANDLE;
    XrAction recenter_ = XR_NULL_HANDLE;
};
