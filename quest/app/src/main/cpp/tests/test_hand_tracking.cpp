// ハンドトラッキング（XR_EXT_hand_tracking + XR_FB_hand_tracking_aim）の入力マッピングと、
// 画面操作・両手ピンチズームとの連携を OpenXR / Android なしで検証する
#undef NDEBUG
#include <cassert>
#include <cmath>
#include <cstdio>
#include <limits>

#include "hand_tracking_logic.h"
#include "screen_layout.h"

namespace {

bool Near(float a, float b, float eps = 1e-4f) {
    return std::fabs(a - b) <= eps;
}

void TestUntrackedFallsBack() {
    HandAimSample sample;
    sample.tracked = false;
    sample.aimValid = true;
    sample.indexPinching = true;
    sample.menuPressed = true;

    bool prevMenu = true;
    HandInput hand;
    bool menuTriggered = true;
    const bool consumed = MapHandAimSample(sample, &prevMenu, &hand, &menuTriggered);
    assert(!consumed);
    assert(!hand.active);
    assert(!menuTriggered);
    assert(!prevMenu);
}

void TestInvalidAimAndSystemGestureSuppressInputWithoutFallback() {
    bool prevMenu = false;
    HandInput hand;
    bool menuTriggered = false;

    // 追跡中だがポインター無効（手を膝に下ろしている等）→ コントローラーへフォールバックさせず active=false
    HandAimSample invalidAim;
    invalidAim.tracked = true;
    invalidAim.aimValid = false;
    invalidAim.indexPinching = true;
    assert(MapHandAimSample(invalidAim, &prevMenu, &hand, &menuTriggered));
    assert(!hand.active);
    assert(Near(hand.trigger, 0.0f));
    assert(!menuTriggered);

    // システムジェスチャー中（Meta メニュー操作中）→ 誤操作を防ぐため active=false
    HandAimSample sysGesture;
    sysGesture.tracked = true;
    sysGesture.aimValid = true;
    sysGesture.systemGesture = true;
    sysGesture.indexPinching = true;
    sysGesture.middlePinching = true;
    assert(MapHandAimSample(sysGesture, &prevMenu, &hand, &menuTriggered));
    assert(!hand.active);
    assert(Near(hand.trigger, 0.0f));
    assert(Near(hand.squeeze, 0.0f));
}

void TestMenuPinchEdgeDetectionDuringSystemGesture() {
    bool prevMenu = false;
    HandInput hand;
    bool menuTriggered = false;

    // 非利き手のメニューピンチは systemGesture と同時に立つ
    HandAimSample s;
    s.tracked = true;
    s.aimValid = false;
    s.systemGesture = true;
    s.menuPressed = true;

    // 1 フレーム目: 立ち上がりエッジで発火
    assert(MapHandAimSample(s, &prevMenu, &hand, &menuTriggered));
    assert(!hand.active);
    assert(menuTriggered);
    assert(prevMenu);

    // 2 フレーム目: 押しっぱなしでは再発火しない
    assert(MapHandAimSample(s, &prevMenu, &hand, &menuTriggered));
    assert(!menuTriggered);
    assert(prevMenu);

    // 離す
    s.menuPressed = false;
    assert(MapHandAimSample(s, &prevMenu, &hand, &menuTriggered));
    assert(!menuTriggered);
    assert(!prevMenu);

    // 再び押すと再発火する
    s.menuPressed = true;
    assert(MapHandAimSample(s, &prevMenu, &hand, &menuTriggered));
    assert(menuTriggered);
}

void TestPinchAndPoseNormalization() {
    bool prevMenu = false;
    HandInput hand;
    bool menuTriggered = false;

    HandAimSample s;
    s.tracked = true;
    s.aimValid = true;
    s.indexPinching = true;
    s.middlePinching = true;
    s.aimPose.position = {0.25f, -0.1f, -0.35f};
    // 非単位クォータニオン（スケール 2 倍）でも正規化される
    s.aimPose.orientation = {0.0f, 0.0f, 0.0f, 2.0f};

    assert(MapHandAimSample(s, &prevMenu, &hand, &menuTriggered));
    assert(hand.active);
    assert(!menuTriggered);
    assert(Near(hand.trigger, 1.0f));
    assert(Near(hand.squeeze, 1.0f));
    assert(Near(hand.stickY, 0.0f));
    assert(Near(hand.aim.position.x, 0.25f));
    assert(Near(hand.aim.position.y, -0.1f));
    assert(Near(hand.aim.position.z, -0.35f));
    assert(Near(hand.aim.orientation.w, 1.0f));

    // ピンチ解除で 0 に戻る
    s.indexPinching = false;
    s.middlePinching = false;
    assert(MapHandAimSample(s, &prevMenu, &hand, &menuTriggered));
    assert(hand.active);
    assert(Near(hand.trigger, 0.0f));
    assert(Near(hand.squeeze, 0.0f));
}

void TestInvalidPoseRejected() {
    bool prevMenu = false;
    HandInput hand;
    bool menuTriggered = false;

    HandAimSample zeroQuat;
    zeroQuat.tracked = true;
    zeroQuat.aimValid = true;
    zeroQuat.aimPose.orientation = {0.0f, 0.0f, 0.0f, 0.0f};
    assert(!IsValidHandPose(zeroQuat.aimPose));
    assert(MapHandAimSample(zeroQuat, &prevMenu, &hand, &menuTriggered));
    assert(!hand.active);

    HandAimSample nanPos;
    nanPos.tracked = true;
    nanPos.aimValid = true;
    nanPos.aimPose.position.x = std::numeric_limits<float>::quiet_NaN();
    assert(!IsValidHandPose(nanPos.aimPose));
    assert(MapHandAimSample(nanPos, &prevMenu, &hand, &menuTriggered));
    assert(!hand.active);
}

void TestTwoHandPinchZoomIntegration() {
    ScreenLayout layout;
    layout.distance = 2.0f;
    layout.angleDeg = 60.0f;
    layout.curve = 0.0f;
    RecenterLayout(&layout, Posef{});

    bool prevMenu[2] = {false, false};
    HandInput hands[2];
    bool menu[2] = {false, false};

    HandAimSample left;
    left.tracked = true;
    left.aimValid = true;
    left.indexPinching = true;
    left.aimPose.position = {-0.15f, 0.0f, -0.3f};

    HandAimSample right;
    right.tracked = true;
    right.aimValid = true;
    right.indexPinching = true;
    right.aimPose.position = {0.15f, 0.0f, -0.3f};

    assert(MapHandAimSample(left, &prevMenu[0], &hands[0], &menu[0]));
    assert(MapHandAimSample(right, &prevMenu[1], &hands[1], &menu[1]));
    assert(hands[0].active && hands[1].active);
    assert(hands[0].trigger > kTriggerPress && hands[1].trigger > kTriggerPress);

    TwoHandGrabState twoHand = BeginTwoHandGrab(hands[0].aim, hands[1].aim, layout);

    // 両手を 1.5 倍に広げると、画面サイズ（angleDeg）が 60° -> 90° へ拡大する
    left.aimPose.position.x = -0.225f;
    right.aimPose.position.x = 0.225f;
    assert(MapHandAimSample(left, &prevMenu[0], &hands[0], &menu[0]));
    assert(MapHandAimSample(right, &prevMenu[1], &hands[1], &menu[1]));
    UpdateTwoHandGrab(&twoHand, hands[0].aim, hands[1].aim, Vec3f{0.0f, 0.0f, 0.0f}, 0.0f, &layout);
    assert(Near(layout.angleDeg, 90.0f, 0.1f));
}

}  // namespace

int main() {
    TestUntrackedFallsBack();
    TestInvalidAimAndSystemGestureSuppressInputWithoutFallback();
    TestMenuPinchEdgeDetectionDuringSystemGesture();
    TestPinchAndPoseNormalization();
    TestInvalidPoseRejected();
    TestTwoHandPinchZoomIntegration();
    std::printf("test_hand_tracking: ok\n");
    return 0;
}
