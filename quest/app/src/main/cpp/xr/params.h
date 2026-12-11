#pragma once

#include <string>

#include "connection_store.h"
#include "screen_layout.h"
#include "xr_context.h"

// 実行時パラメータ。`adb shell setprop debug.vellum.<name> <value>` で変更する
struct Params {
    float angleDeg = 80.0f;      // debug.vellum.angle    centralAngle（度）
    float radius = 20.0f;        // debug.vellum.radius   m
    int srgb = 1;                // debug.vellum.srgb     1: GL_SRGB8_ALPHA8 / 0: GL_RGBA8
    int flags = 1;               // debug.vellum.flags    bit0 SHARPENING, bit1 NORMAL_SUPER_SAMPLING
    int image = 0;               // debug.vellum.image    画像 index
    int quad = 0;                // debug.vellum.quad     1: quad レイヤーで表示
    std::string recenter = "0";  // debug.vellum.recenter 値が変わったら再センタリング
    std::string host;            // debug.vellum.host     QVDP サーバー。未設定なら保存値 → kDefaultHost、"none" で静止画モード（空）
    int port = kDefaultPort;     // debug.vellum.port     QVDP サーバーのポート（host が保存値のときは保存したポート）
    bool hostExplicit = false;   // host が debug.vellum.host の明示値か（connection.txt に保存する対象）
    int refresh = 0;             // debug.vellum.refresh  表示リフレッシュレート（Hz）。0 なら対応する最大
    std::string decoder;         // debug.vellum.decoder  HEVC デコーダ名。空なら既定（AMediaCodec_createDecoderByType）
    int video = 1;               // debug.vellum.video    0 で動画デコード能力なしを宣言する（A/B 比較用）
    std::string probe;           // debug.vellum.probe    "x,y"。1 秒に 1 回その画素をログに出す（既定は空 = 無効）

    bool operator==(const Params& other) const;
    bool operator!=(const Params& other) const { return !(*this == other); }
};

// debug.vellum.* を読む。未設定・解釈できない値は既定値を使う。
// 接続先は「setprop の明示値 > savedConnection（保存値。無ければ nullptr）> 既定」の順で決める
Params ReadParams(const ConnectionEndpoint* savedConnection);

// 右コントローラーの A/B ボタンで画像を送り、左コントローラーの X ボタンで再センタリングする。
// 左右の aim pose・トリガー・グリップ・親指スティックの前後は、画面をつかむ・操作バーの操作に使う。
// Touch コントローラー（/interaction_profiles/oculus/touch_controller）に加えて、
// Quest のハンドトラッキング（XR_EXT_hand_tracking + XR_FB_hand_tracking_aim /
// XR_EXT_hand_interaction）にも対応し、コントローラーを置くと自動で手操作へ切り替わる
class ControllerInput {
public:
    // session 生成後、最初の xrSyncActions より前に 1 回呼ぶ
    bool Init(XrInstance instance, XrSession session, bool hasHandTracking = false,
              bool hasHandTrackingAim = false, bool hasHandInteraction = false);
    void Shutdown();

    // FOCUSED のときだけ入力を同期し、A の押下で +1、B の押下で -1 を返す。
    // recenterPressed が非 null なら、左 X ボタンが押されたか（debug.vellum.recenter と同じ
    // 再センタリングを起こす用）を返す
    int PollImageStep(XrSessionState sessionState, bool* recenterPressed = nullptr);

    // 直前の PollImageStep で入力を同期できていれば、左右（0: 左, 1: 右）の aim pose を
    // space 上で time に位置づけ、トリガー（ピンチ）・グリップ・スティックの値と合わせて返す。
    // ハンドトラッキングが有効な手は XR_FB_hand_tracking_aim を優先し、非利き手のメニューピンチを
    // 検出したフレームでは handMenuPressed に true を返す。
    // 同期できていない・pose が無効な手は active = false
    void ReadHands(XrSpace space, XrTime time, HandInput hands[2], bool* handMenuPressed = nullptr);

private:
    bool WasPressed(XrAction action) const;
    float ReadFloat(XrAction action, XrPath subactionPath) const;
    void SuggestHandInteractionBindings();
    void InitHandTrackers();
    bool ReadHandTrackerAim(int handIndex, XrSpace space, XrTime time, HandInput* outHand,
                            bool* outMenuTriggered);

    XrInstance instance_ = XR_NULL_HANDLE;
    XrSession session_ = XR_NULL_HANDLE;
    XrActionSet actionSet_ = XR_NULL_HANDLE;
    XrAction nextImage_ = XR_NULL_HANDLE;
    XrAction prevImage_ = XR_NULL_HANDLE;
    XrAction recenter_ = XR_NULL_HANDLE;
    XrAction aimPose_ = XR_NULL_HANDLE;
    XrAction trigger_ = XR_NULL_HANDLE;
    XrAction squeeze_ = XR_NULL_HANDLE;
    XrAction thumbstickY_ = XR_NULL_HANDLE;
    XrPath handPaths_[2] = {XR_NULL_PATH, XR_NULL_PATH};
    XrSpace aimSpaces_[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};
    bool synced_ = false;

    // XR_EXT_hand_tracking + XR_FB_hand_tracking_aim
    PFN_xrCreateHandTrackerEXT createHandTracker_ = nullptr;
    PFN_xrDestroyHandTrackerEXT destroyHandTracker_ = nullptr;
    PFN_xrLocateHandJointsEXT locateHandJoints_ = nullptr;
    XrHandTrackerEXT handTrackers_[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};
    bool prevHandMenuPressed_[2] = {false, false};
};
