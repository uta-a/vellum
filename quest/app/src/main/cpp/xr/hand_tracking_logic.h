#pragma once

#include "screen_layout.h"

// OpenXR の XR_EXT_hand_tracking + XR_FB_hand_tracking_aim から得た 1 フレーム分の
// 片手の状態を、Vellum 共通の HandInput へ変換する純粋ロジック。
// OpenXR / Android に依存しないため、ホスト単体テスト（tests/）から直接検証できる。
struct HandAimSample {
    bool tracked = false;         // XrHandJointLocationsEXT::isActive
    bool aimValid = false;        // XR_HAND_TRACKING_AIM_VALID_BIT_FB
    bool systemGesture = false;   // XR_HAND_TRACKING_AIM_SYSTEM_GESTURE_BIT_FB
    bool indexPinching = false;   // XR_HAND_TRACKING_AIM_INDEX_PINCHING_BIT_FB
    bool middlePinching = false;  // XR_HAND_TRACKING_AIM_MIDDLE_PINCHING_BIT_FB
    bool menuPressed = false;     // XR_HAND_TRACKING_AIM_MENU_PRESSED_BIT_FB
    Posef aimPose;                // XrHandTrackingAimStateFB::aimPose
};

// sample.aimPose が有限値かつ非ゼロの回転を持つか検証する
bool IsValidHandPose(const Posef& pose);

// ハンドトラッキングのサンプルを HandInput に変換する。
// 戻り値が true のとき、この手はハンドトラッキングで追跡中のため呼び出し側は
// コントローラー等の別入力へフォールバックしてはならない（システムジェスチャー中や
// ポインター無効時は outHand->active = false のまま true を返す）。
// prevMenuPressed を使って非利き手メニューピンチの立ち上がりエッジを *outMenuTriggered へ返す。
bool MapHandAimSample(const HandAimSample& sample, bool* prevMenuPressed, HandInput* outHand,
                      bool* outMenuTriggered);
