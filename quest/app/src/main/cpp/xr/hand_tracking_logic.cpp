#include "hand_tracking_logic.h"

#include <cmath>

bool IsValidHandPose(const Posef& pose) {
    if (!std::isfinite(pose.position.x) || !std::isfinite(pose.position.y) ||
        !std::isfinite(pose.position.z) || !std::isfinite(pose.orientation.x) ||
        !std::isfinite(pose.orientation.y) || !std::isfinite(pose.orientation.z) ||
        !std::isfinite(pose.orientation.w)) {
        return false;
    }
    const float normSq = pose.orientation.x * pose.orientation.x +
                         pose.orientation.y * pose.orientation.y +
                         pose.orientation.z * pose.orientation.z +
                         pose.orientation.w * pose.orientation.w;
    return normSq > 1e-8f;
}

bool MapHandAimSample(const HandAimSample& sample, bool* prevMenuPressed, HandInput* outHand,
                      bool* outMenuTriggered) {
    if (outHand != nullptr) {
        *outHand = HandInput{};
    }
    if (outMenuTriggered != nullptr) {
        *outMenuTriggered = false;
    }

    if (!sample.tracked) {
        if (prevMenuPressed != nullptr) {
            *prevMenuPressed = false;
        }
        return false;
    }

    // 非利き手のメニューピンチは systemGesture と同時に立つことがあるため、
    // systemGesture によるポインター抑止より前に立ち上がりエッジを検出する
    const bool wasMenuPressed = prevMenuPressed != nullptr && *prevMenuPressed;
    if (prevMenuPressed != nullptr) {
        *prevMenuPressed = sample.menuPressed;
    }
    if (outMenuTriggered != nullptr && sample.menuPressed && !wasMenuPressed) {
        *outMenuTriggered = true;
    }

    // システムジェスチャー中・Aim 無効・不正ポーズのときは誤操作を防ぐため active = false
    if (sample.systemGesture || !sample.aimValid || !IsValidHandPose(sample.aimPose)) {
        return true;
    }

    if (outHand != nullptr) {
        const float norm = std::sqrt(sample.aimPose.orientation.x * sample.aimPose.orientation.x +
                                     sample.aimPose.orientation.y * sample.aimPose.orientation.y +
                                     sample.aimPose.orientation.z * sample.aimPose.orientation.z +
                                     sample.aimPose.orientation.w * sample.aimPose.orientation.w);
        const float invNorm = 1.0f / norm;
        outHand->active = true;
        outHand->aim.position = sample.aimPose.position;
        outHand->aim.orientation = {sample.aimPose.orientation.x * invNorm,
                                    sample.aimPose.orientation.y * invNorm,
                                    sample.aimPose.orientation.z * invNorm,
                                    sample.aimPose.orientation.w * invNorm};
        // Meta ランタイム側のヒステリシス付きピンチ確定ビットをそのまま trigger / squeeze に変換する
        outHand->trigger = sample.indexPinching ? 1.0f : 0.0f;
        outHand->squeeze = sample.middlePinching ? 1.0f : 0.0f;
        outHand->stickY = 0.0f;
    }
    return true;
}
