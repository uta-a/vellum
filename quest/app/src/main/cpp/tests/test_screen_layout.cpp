// 画面の配置（ScreenLayout）のレイヤー変換・ヒットテスト・つかみ・保存形式を、GL / OpenXR なしでホスト上から検証する
#undef NDEBUG
#include <cassert>
#include <cmath>
#include <cstdio>
#include <string>

#include "screen_layout.h"

namespace {

constexpr float kPi = 3.14159265358979f;
constexpr float kDegToRad = kPi / 180.0f;

bool Near(float a, float b, float eps = 1e-3f) {
    return std::fabs(a - b) <= eps;
}

bool NearVec(const Vec3f& a, const Vec3f& b, float eps = 1e-3f) {
    return Near(a.x, b.x, eps) && Near(a.y, b.y, eps) && Near(a.z, b.z, eps);
}

// 向きの比較は回転後の軸で行う（q と -q は同じ回転）
bool SameRotation(const Quatf& a, const Quatf& b, float eps = 1e-3f) {
    return NearVec(Rotate(a, {1, 0, 0}), Rotate(b, {1, 0, 0}), eps) &&
           NearVec(Rotate(a, {0, 1, 0}), Rotate(b, {0, 1, 0}), eps) &&
           NearVec(Rotate(a, {0, 0, 1}), Rotate(b, {0, 0, 1}), eps);
}

Quatf AxisAngle(const Vec3f& axis, float angle) {
    const float s = std::sin(angle * 0.5f);
    return {axis.x * s, axis.y * s, axis.z * s, std::cos(angle * 0.5f)};
}

// 従来の MakeYawPitchPose と同じ組み立て（yaw → pitch、roll なし）
Quatf YawPitch(float yawDeg, float pitchDeg) {
    return Multiply(AxisAngle({0, 1, 0}, yawDeg * kDegToRad), AxisAngle({1, 0, 0}, pitchDeg * kDegToRad));
}

Posef MakePose(const Quatf& q, const Vec3f& p) {
    Posef pose;
    pose.orientation = q;
    pose.position = p;
    return pose;
}

Vec3f Forward(const Quatf& q) {
    return Rotate(q, {0, 0, -1});
}

Ray RayFrom(const Vec3f& origin, const Vec3f& target) {
    Vec3f d = {target.x - origin.x, target.y - origin.y, target.z - origin.z};
    const float len = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
    Ray ray;
    ray.origin = origin;
    ray.direction = {d.x / len, d.y / len, d.z / len};
    return ray;
}

// 頭（yaw 30°、pitch 10°、roll 15°）の正面に置いた既定の画面
ScreenLayout MakeCenteredLayout(Posef* headOut) {
    const Quatf roll = AxisAngle({0, 0, 1}, 15.0f * kDegToRad);
    const Posef head = MakePose(Multiply(YawPitch(30.0f, 10.0f), roll), {0.1f, 1.6f, -0.2f});
    ScreenLayout layout;
    layout.distance = 20.0f;
    layout.angleDeg = 70.0f;
    layout.curve = 1.0f;
    RecenterLayout(&layout, head);
    if (headOut != nullptr) {
        *headOut = head;
    }
    return layout;
}

void TestRemoveRoll() {
    const Quatf withRoll = Multiply(YawPitch(-40.0f, 25.0f), AxisAngle({0, 0, 1}, 50.0f * kDegToRad));
    const Quatf removed = RemoveRoll(withRoll);
    assert(SameRotation(removed, YawPitch(-40.0f, 25.0f)));
    // 右方向は水平になる
    assert(Near(Rotate(removed, {1, 0, 0}).y, 0.0f));
    // 真上を向いていても yaw を保つ
    const Quatf up = YawPitch(60.0f, 90.0f);
    assert(SameRotation(RemoveRoll(up), up));
    const Quatf down = YawPitch(-120.0f, -90.0f);
    assert(SameRotation(RemoveRoll(down), down));
}

void TestLayerShape() {
    Posef head;
    ScreenLayout layout = MakeCenteredLayout(&head);
    const float aspect = 16.0f / 9.0f;

    // c = 1 は従来（頭を軸にした radius = d、centralAngle = angle、向きは頭の yaw・pitch）と一致する
    const LayerShape cylinder = ComputeLayerShape(layout, aspect, true);
    assert(cylinder.cylinder);
    assert(Near(cylinder.radius, 20.0f));
    assert(Near(cylinder.centralAngle, 70.0f * kDegToRad));
    assert(NearVec(cylinder.pose.position, head.position));
    assert(SameRotation(cylinder.pose.orientation, YawPitch(30.0f, 10.0f)));
    // 画面中心は軸から -Z に radius
    const Vec3f f = Forward(layout.pose.orientation);
    assert(NearVec(layout.pose.position,
                   {head.position.x + 20.0f * f.x, head.position.y + 20.0f * f.y, head.position.z + 20.0f * f.z}));
    assert(Near(cylinder.width, 20.0f * 70.0f * kDegToRad));
    assert(Near(cylinder.height, cylinder.width / aspect));

    // c = 0.5 は半径 2d、中心角は半分、軸は画面中心から 2d 後ろ
    layout.curve = 0.5f;
    const LayerShape half = ComputeLayerShape(layout, aspect, true);
    assert(half.cylinder);
    assert(Near(half.radius, 40.0f));
    assert(Near(half.centralAngle, 35.0f * kDegToRad));
    assert(NearVec(half.pose.position, {layout.pose.position.x - 40.0f * f.x, layout.pose.position.y - 40.0f * f.y,
                                        layout.pose.position.z - 40.0f * f.z}));

    // c → 0 は quad（画面中心、W x W/aspect）
    for (const float c : {0.02f, 0.01f, 0.0f}) {
        layout.curve = c;
        const LayerShape quad = ComputeLayerShape(layout, aspect, true);
        assert(!quad.cylinder);
        assert(NearVec(quad.pose.position, layout.pose.position));
        assert(SameRotation(quad.pose.orientation, layout.pose.orientation));
        assert(Near(quad.width, 20.0f * 70.0f * kDegToRad));
        assert(Near(quad.height, quad.width / aspect));
    }
    // シリンダー拡張が無ければ c = 1 でも quad
    layout.curve = 1.0f;
    assert(!ComputeLayerShape(layout, aspect, false).cylinder);
}

void TestHitScreen() {
    Posef head;
    ScreenLayout layout = MakeCenteredLayout(&head);
    const float aspect = 16.0f / 9.0f;
    const Quatf facing = layout.pose.orientation;

    for (const float c : {1.0f, 0.5f, 0.0f}) {
        layout.curve = c;
        const LayerShape shape = ComputeLayerShape(layout, aspect, true);
        // 頭から画面中心へ
        const RayHit center = HitScreen(shape, RayFrom(head.position, layout.pose.position));
        assert(center.hit);
        assert(Near(center.t, 20.0f, 1e-2f));
        assert(Near(center.x, 0.0f, 1e-2f) && Near(center.y, 0.0f, 1e-2f));
        assert(NearVec(center.point, layout.pose.position, 1e-2f));

        // 右へ 30°（半幅 35° の内側）は当たる、40° は外れる
        const Ray right30 = MakeAimRay(MakePose(Multiply(facing, AxisAngle({0, 1, 0}, -30.0f * kDegToRad)),
                                                head.position));
        const RayHit inside = HitScreen(shape, right30);
        assert(inside.hit);
        assert(inside.x > 0.0f);
        if (c == 1.0f) {
            assert(Near(inside.x, 20.0f * 30.0f * kDegToRad, 1e-2f));
        }
        const Ray right40 = MakeAimRay(MakePose(Multiply(facing, AxisAngle({0, 1, 0}, -40.0f * kDegToRad)),
                                                head.position));
        assert(!HitScreen(shape, right40).hit);

        // 真後ろは外れる
        const Ray back = MakeAimRay(MakePose(Multiply(facing, AxisAngle({0, 1, 0}, kPi)), head.position));
        assert(!HitScreen(shape, back).hit);

        // 上端より上（高さの半分 + 少し）は外れる
        const float halfHeight = shape.height * 0.5f;
        const Vec3f up = Rotate(facing, {0, 1, 0});
        const Vec3f above = {layout.pose.position.x + up.x * (halfHeight + 0.2f),
                             layout.pose.position.y + up.y * (halfHeight + 0.2f),
                             layout.pose.position.z + up.z * (halfHeight + 0.2f)};
        assert(!HitScreen(shape, RayFrom(head.position, above)).hit);
    }
}

void TestHitBar() {
    Posef head;
    ScreenLayout layout = MakeCenteredLayout(&head);
    const float aspect = 16.0f / 9.0f;
    const BarGeometry bar = ComputeBarGeometry(layout, aspect);
    const float screenWidth = 20.0f * 70.0f * kDegToRad;
    assert(Near(bar.width, screenWidth * kBarWidthRatio));
    assert(Near(bar.height, bar.width * kBarPixelHeight / kBarPixelWidth));

    // 操作バーは画面の上端のすぐ上
    const Vec3f up = Rotate(layout.pose.orientation, {0, 1, 0});
    const float offset = screenWidth / aspect * 0.5f + screenWidth * kBarGapRatio + bar.height * 0.5f;
    assert(NearVec(bar.pose.position, {layout.pose.position.x + up.x * offset, layout.pose.position.y + up.y * offset,
                                       layout.pose.position.z + up.z * offset}));

    // バーの各行のスライドバーの上に当てる
    const Vec3f right = Rotate(bar.pose.orientation, {1, 0, 0});
    auto pointAt = [&](float u, float v) {
        const float x = (u - 0.5f) * bar.width;
        const float y = (0.5f - v) * bar.height;
        return Vec3f{bar.pose.position.x + right.x * x + up.x * y, bar.pose.position.y + right.y * x + up.y * y,
                     bar.pose.position.z + right.z * x + up.z * y};
    };
    const float trackU = (kBarTrackX0 + kBarTrackX1) * 0.5f / kBarPixelWidth;
    const BarControl expected[] = {BarControl::kCurve, BarControl::kSize, BarControl::kDistance, BarControl::kSharpen};
    for (int row = 0; row < kBarRows; ++row) {
        const float v = (row + 0.5f) / kBarRows;
        const RayHit hit = HitQuad(bar.pose, bar.width, bar.height, RayFrom(head.position, pointAt(trackU, v)));
        assert(hit.hit);
        float u = 0.0f;
        float vv = 0.0f;
        BarUv(bar, hit.x, hit.y, &u, &vv);
        assert(Near(u, trackU) && Near(vv, v));
        assert(BarControlAt(u, vv) == expected[row]);
    }
    // ラベルの上は操作なし（当たりはする）
    const RayHit label = HitQuad(bar.pose, bar.width, bar.height, RayFrom(head.position, pointAt(0.05f, 0.1f)));
    assert(label.hit);
    float lu = 0.0f;
    float lv = 0.0f;
    BarUv(bar, label.x, label.y, &lu, &lv);
    assert(BarControlAt(lu, lv) == BarControl::kNone);
    // バーの外（右・上）は外れる
    assert(!HitQuad(bar.pose, bar.width, bar.height, RayFrom(head.position, pointAt(1.1f, 0.5f))).hit);
    assert(!HitQuad(bar.pose, bar.width, bar.height, RayFrom(head.position, pointAt(0.5f, -0.2f))).hit);
    // 画面とバーの隙間は、画面にもバーにも当たらない
    const RayHit gap = HitQuad(bar.pose, bar.width, bar.height, RayFrom(head.position, pointAt(0.5f, 1.05f)));
    assert(!gap.hit);
    assert(!HitScreen(ComputeLayerShape(layout, aspect, true), RayFrom(head.position, pointAt(0.5f, 1.05f))).hit);

    // スライドバーの値の割り当て（端は丸める）
    const float u0 = static_cast<float>(kBarTrackX0) / kBarPixelWidth;
    const float u1 = static_cast<float>(kBarTrackX1) / kBarPixelWidth;
    assert(Near(SliderValueAt(BarControl::kCurve, u0), 0.0f));
    assert(Near(SliderValueAt(BarControl::kCurve, u1), 1.0f));
    assert(Near(SliderValueAt(BarControl::kSize, 0.0f), kMinAngleDeg));
    assert(Near(SliderValueAt(BarControl::kSize, 1.0f), kMaxAngleDeg));
    assert(Near(SliderValueAt(BarControl::kDistance, u0), kMinDistance));
    assert(Near(SliderValueAt(BarControl::kDistance, u1), kMaxDistance, 1e-2f));
    // 値 → 位置 → 値 が戻る
    ScreenLayout sample = layout;
    sample.distance = 3.0f;
    const float f = SliderFraction(BarControl::kDistance, sample);
    assert(Near(SliderValueAt(BarControl::kDistance, u0 + f * (u1 - u0)), 3.0f, 1e-3f));

    // 距離の変更は頭→画面中心の方向を保つ
    ScreenLayout moved = layout;
    ApplySliderValue(BarControl::kDistance, 5.0f, head.position, &moved);
    assert(Near(moved.distance, 5.0f));
    const Vec3f fwd = Forward(layout.pose.orientation);
    assert(NearVec(moved.pose.position, {head.position.x + fwd.x * 5.0f, head.position.y + fwd.y * 5.0f,
                                         head.position.z + fwd.z * 5.0f}));
    assert(SameRotation(moved.pose.orientation, layout.pose.orientation));
}

void TestGrab() {
    ScreenLayout layout = MakeCenteredLayout(nullptr);
    const Posef c0 = MakePose(YawPitch(10.0f, -20.0f), {0.2f, 1.2f, -0.4f});
    const GrabState grab = BeginGrab(c0, layout.pose);
    // つかんだ瞬間は動かない
    const Posef same = GrabbedScreenPose(grab, c0);
    assert(NearVec(same.position, layout.pose.position));
    assert(SameRotation(same.orientation, layout.pose.orientation));

    // 世界の Y 軸まわりに 25° 回して移動: S = C · C0⁻¹ · S0（roll は生じない）
    const Posef c1 = MakePose(Multiply(AxisAngle({0, 1, 0}, 25.0f * kDegToRad), c0.orientation), {0.5f, 1.3f, -0.1f});
    const Posef moved = GrabbedScreenPose(grab, c1);
    const Posef expected = Multiply(c1, Multiply(Inverse(c0), layout.pose));
    assert(NearVec(moved.position, expected.position, 1e-2f));
    assert(SameRotation(moved.orientation, expected.orientation));
    // コントローラーとの相対位置は保たれる
    const Posef relative = Multiply(Inverse(c1), moved);
    assert(NearVec(relative.position, grab.relative.position, 1e-2f));

    // コントローラーを前方軸まわりに 40° ひねっても、画面は傾かない（roll を捨てる）
    const Posef twisted = MakePose(Multiply(c0.orientation, AxisAngle({0, 0, 1}, 40.0f * kDegToRad)), c0.position);
    const Posef noRoll = GrabbedScreenPose(grab, twisted);
    assert(Near(Rotate(noRoll.orientation, {1, 0, 0}).y, 0.0f));
    const Posef raw = Multiply(twisted, grab.relative);
    assert(NearVec(noRoll.position, raw.position));
    assert(NearVec(Forward(noRoll.orientation), Forward(raw.orientation)));

    // スティックでレイ方向（コントローラーの -Z）に押し出す
    GrabState pushed = grab;
    const Vec3f head = {0.0f, 1.6f, 0.0f};
    PushGrab(&pushed, c0, head, 2.0f);
    const Posef far = GrabbedScreenPose(pushed, c0);
    const Vec3f ray = Forward(c0.orientation);
    assert(NearVec(far.position, {layout.pose.position.x + ray.x * 2.0f, layout.pose.position.y + ray.y * 2.0f,
                                  layout.pose.position.z + ray.z * 2.0f}));
    // kMaxDistance を超える押し出しはしない
    GrabState tooFar = grab;
    PushGrab(&tooFar, c0, head, kMaxDistance + 20.0f);
    assert(NearVec(tooFar.relative.position, grab.relative.position));
}

HandInput Hand(const Posef& aim, float trigger, float stickY = 0.0f) {
    HandInput hand;
    hand.active = true;
    hand.aim = aim;
    hand.trigger = trigger;
    hand.stickY = stickY;
    return hand;
}

Posef AimAt(const Vec3f& origin, const Vec3f& target) {
    const Ray ray = RayFrom(origin, target);
    const float yaw = std::atan2(-ray.direction.x, -ray.direction.z);
    const float pitch = std::atan2(ray.direction.y, std::hypot(ray.direction.x, ray.direction.z));
    return MakePose(YawPitch(yaw / kDegToRad, pitch / kDegToRad), origin);
}

void TestInteraction() {
    Posef head;
    ScreenLayout layout = MakeCenteredLayout(&head);
    const float aspect = 16.0f / 9.0f;
    ScreenInteraction interaction;
    const Vec3f handPos = {head.position.x + 0.2f, head.position.y - 0.3f, head.position.z};
    HandInput hands[2];
    int64_t now = 1000000;

    // 画面に当てると操作バーが出てカーソルが出る
    hands[1] = Hand(AimAt(handPos, layout.pose.position), 0.0f);
    assert(!interaction.Update(&layout, aspect, true, head.position, hands, 0.016f, now));
    assert(interaction.BarVisible());
    assert(interaction.Cursor(1).visible && !interaction.Cursor(0).visible);
    assert(NearVec(interaction.Cursor(1).position, layout.pose.position, 1e-2f));

    // トリガー 0.5 では押下にならない
    hands[1].trigger = 0.5f;
    interaction.Update(&layout, aspect, true, head.position, hands, 0.016f, now += 16000);
    assert(!interaction.Grabbing());
    // 0.7 でつかみ、0.5 のままではつかみ続ける
    hands[1].trigger = 0.7f;
    interaction.Update(&layout, aspect, true, head.position, hands, 0.016f, now += 16000);
    assert(interaction.Grabbing());
    hands[1].trigger = 0.5f;
    interaction.Update(&layout, aspect, true, head.position, hands, 0.016f, now += 16000);
    assert(interaction.Grabbing());

    // コントローラーを 1m 右へ動かすと画面も 1m 右へ
    const Vec3f before = layout.pose.position;
    hands[1].aim.position.x += 1.0f;
    assert(interaction.Update(&layout, aspect, true, head.position, hands, 0.016f, now += 16000));
    assert(NearVec(layout.pose.position, {before.x + 1.0f, before.y, before.z}, 1e-2f));
    assert(Near(layout.distance, 20.0f));

    // 離すと距離を頭からの距離に更新する
    hands[1].trigger = 0.3f;
    interaction.Update(&layout, aspect, true, head.position, hands, 0.016f, now += 16000);
    assert(!interaction.Grabbing());
    const float dx = layout.pose.position.x - head.position.x;
    const float dy = layout.pose.position.y - head.position.y;
    const float dz = layout.pose.position.z - head.position.z;
    assert(Near(layout.distance, std::sqrt(dx * dx + dy * dy + dz * dz), 1e-3f));

    // 操作バーの丸まり具合のスライドバーを左端までドラッグすると 0 になる
    BarGeometry bar = ComputeBarGeometry(layout, aspect);
    const Vec3f right = Rotate(bar.pose.orientation, {1, 0, 0});
    const Vec3f up = Rotate(bar.pose.orientation, {0, 1, 0});
    auto pointAt = [&](const BarGeometry& b, float u, float v) {
        const float x = (u - 0.5f) * b.width;
        const float y = (0.5f - v) * b.height;
        return Vec3f{b.pose.position.x + right.x * x + up.x * y, b.pose.position.y + right.y * x + up.y * y,
                     b.pose.position.z + right.z * x + up.z * y};
    };
    const float trackMid = (kBarTrackX0 + kBarTrackX1) * 0.5f / kBarPixelWidth;
    hands[0] = Hand(AimAt(handPos, pointAt(bar, trackMid, 0.125f)), 0.0f);
    hands[1].active = false;
    interaction.Update(&layout, aspect, true, head.position, hands, 0.016f, now += 16000);
    assert(interaction.HoveredControl() == BarControl::kCurve);
    hands[0].trigger = 1.0f;
    assert(interaction.Update(&layout, aspect, true, head.position, hands, 0.016f, now += 16000));
    assert(interaction.ActiveControl() == BarControl::kCurve);
    assert(Near(layout.curve, 0.5f, 1e-2f));
    // ドラッグ中はバーの外（左）へ出ても値を更新し、端で丸める
    hands[0].aim = AimAt(handPos, pointAt(bar, -0.2f, 0.125f));
    interaction.Update(&layout, aspect, true, head.position, hands, 0.016f, now += 16000);
    assert(Near(layout.curve, 0.0f));
    // ドラッグ中はバーの配置を固定する
    assert(NearVec(interaction.Bar().pose.position, bar.pose.position));
    hands[0].trigger = 0.0f;
    interaction.Update(&layout, aspect, true, head.position, hands, 0.016f, now += 16000);
    assert(interaction.ActiveControl() == BarControl::kNone);

    // シャープニングは押した瞬間に切り替わる
    bar = ComputeBarGeometry(layout, aspect);
    const bool sharpen = layout.sharpen;
    hands[0].aim = AimAt(handPos, pointAt(bar, trackMid, 0.875f));
    hands[0].trigger = 1.0f;
    assert(interaction.Update(&layout, aspect, true, head.position, hands, 0.016f, now += 16000));
    assert(layout.sharpen == !sharpen);
    interaction.Update(&layout, aspect, true, head.position, hands, 0.016f, now += 16000);
    assert(layout.sharpen == !sharpen);
    hands[0].trigger = 0.0f;
    interaction.Update(&layout, aspect, true, head.position, hands, 0.016f, now += 16000);

    // どこにも当たらなくなって 3 秒で操作バーを隠す
    hands[0].aim = MakePose(Multiply(layout.pose.orientation, AxisAngle({0, 1, 0}, kPi)), handPos);
    interaction.Update(&layout, aspect, true, head.position, hands, 0.016f, now += 16000);
    assert(interaction.BarVisible());
    interaction.Update(&layout, aspect, true, head.position, hands, 0.016f, now += 2900000);
    assert(interaction.BarVisible());
    interaction.Update(&layout, aspect, true, head.position, hands, 0.016f, now += 200000);
    assert(!interaction.BarVisible());
    assert(!interaction.Cursor(0).visible);
}

void TestSerialize() {
    ScreenLayout defaults;
    defaults.distance = 20.0f;
    defaults.angleDeg = 70.0f;
    defaults.curve = 1.0f;
    defaults.sharpen = true;

    ScreenLayout layout = MakeCenteredLayout(nullptr);
    layout.distance = 3.25f;
    layout.angleDeg = 95.5f;
    layout.curve = 0.37f;
    layout.sharpen = false;

    // 往復で同じ値に戻る
    ScreenLayout parsed;
    assert(ParseLayout(SerializeLayout(layout), defaults, &parsed));
    assert(parsed.distance == layout.distance && parsed.angleDeg == layout.angleDeg &&
           parsed.curve == layout.curve && parsed.sharpen == layout.sharpen);
    assert(NearVec(parsed.pose.position, layout.pose.position, 1e-6f));
    assert(SameRotation(parsed.pose.orientation, layout.pose.orientation, 1e-5f));

    // CRLF・空白・未知のキーがあっても読める
    std::string crlf;
    for (const char c : SerializeLayout(layout)) {
        if (c == '\n') {
            crlf += "\r\n";
        } else {
            crlf += c;
        }
    }
    crlf += "unknown=1\r\n";
    assert(ParseLayout(crlf, defaults, &parsed));
    assert(parsed.curve == layout.curve);

    // 壊れた値・範囲外は項目ごとに既定へ戻す（pose は有効なまま）
    std::string broken = SerializeLayout(layout);
    auto replace = [&](const char* key, const char* value) {
        const std::string prefix = std::string(key) + "=";
        const size_t pos = broken.find(prefix);
        assert(pos != std::string::npos);
        const size_t end = broken.find('\n', pos);
        broken.replace(pos, end - pos, prefix + value);
    };
    replace("distance", "abc");
    replace("angle", "500");
    replace("curve", "-0.5");
    replace("sharpen", "2");
    assert(ParseLayout(broken, defaults, &parsed));
    assert(parsed.distance == defaults.distance && parsed.angleDeg == defaults.angleDeg &&
           parsed.curve == defaults.curve && parsed.sharpen == defaults.sharpen);
    assert(NearVec(parsed.pose.position, layout.pose.position, 1e-6f));

    broken = SerializeLayout(layout);
    replace("distance", "nan");
    replace("angle", "inf");
    replace("curve", "0.5x");
    assert(ParseLayout(broken, defaults, &parsed));
    assert(parsed.distance == defaults.distance && parsed.angleDeg == defaults.angleDeg &&
           parsed.curve == defaults.curve && parsed.sharpen == layout.sharpen);

    // pose が壊れていれば false（呼び出し側で頭の正面に置き直す）。他の項目は読む
    broken = SerializeLayout(layout);
    replace("rot_w", "");
    assert(!ParseLayout(broken, defaults, &parsed));
    assert(parsed.distance == layout.distance);
    broken = SerializeLayout(layout);
    replace("rot_x", "0");
    replace("rot_y", "0");
    replace("rot_z", "0");
    replace("rot_w", "0");
    assert(!ParseLayout(broken, defaults, &parsed));
    broken = SerializeLayout(layout);
    replace("pos_x", "1e9");
    assert(!ParseLayout(broken, defaults, &parsed));

    // roll の入った向きは roll を捨てて読む
    broken = SerializeLayout(layout);
    const Quatf rolled = Multiply(YawPitch(20.0f, 5.0f), AxisAngle({0, 0, 1}, 30.0f * kDegToRad));
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%.9g", rolled.x);
    replace("rot_x", buffer);
    std::snprintf(buffer, sizeof(buffer), "%.9g", rolled.y);
    replace("rot_y", buffer);
    std::snprintf(buffer, sizeof(buffer), "%.9g", rolled.z);
    replace("rot_z", buffer);
    std::snprintf(buffer, sizeof(buffer), "%.9g", rolled.w);
    replace("rot_w", buffer);
    assert(ParseLayout(broken, defaults, &parsed));
    assert(SameRotation(parsed.pose.orientation, YawPitch(20.0f, 5.0f)));

    // 版が違う・空・ゴミは全部既定
    broken = SerializeLayout(layout);
    replace("version", "2");
    assert(!ParseLayout(broken, defaults, &parsed));
    assert(parsed.distance == defaults.distance && parsed.curve == defaults.curve);
    assert(!ParseLayout("", defaults, &parsed));
    assert(!ParseLayout("\x01\x02garbage\n==\n", defaults, &parsed));
    assert(parsed.angleDeg == defaults.angleDeg && parsed.sharpen == defaults.sharpen);
}

void TestTwoHandGrab() {
    const Vec3f head{0.0f, 1.5f, 0.0f};
    ScreenLayout layout;
    layout.distance = 20.0f;
    layout.angleDeg = 80.0f;
    layout.pose = MakePose(YawPitch(0.0f, 0.0f), {0.0f, 1.5f, -20.0f});

    const Posef left0 = MakePose(YawPitch(0.0f, 0.0f), {-0.2f, 1.2f, -0.4f});
    const Posef right0 = MakePose(YawPitch(0.0f, 0.0f), {+0.2f, 1.2f, -0.4f});
    TwoHandGrabState state = BeginTwoHandGrab(left0, right0, layout);

    // 両手を 1.5 倍に広げると angleDeg が 80° → 120° へ拡大し、画面中心はほぼ動かない
    const Posef leftWide = MakePose(YawPitch(0.0f, 0.0f), {-0.3f, 1.2f, -0.4f});
    const Posef rightWide = MakePose(YawPitch(0.0f, 0.0f), {+0.3f, 1.2f, -0.4f});
    UpdateTwoHandGrab(&state, leftWide, rightWide, head, 0.0f, &layout);
    assert(Near(layout.angleDeg, 120.0f, 0.1f));
    assert(Near(layout.pose.position.x, 0.0f, 0.05f));

    // 両手を右へ -20° 回すと画面が右 (+X) へ移動する
    const Posef leftTurn = MakePose(YawPitch(-20.0f, 0.0f), {-0.2f, 1.2f, -0.4f});
    const Posef rightTurn = MakePose(YawPitch(-20.0f, 0.0f), {+0.2f, 1.2f, -0.4f});
    UpdateTwoHandGrab(&state, leftTurn, rightTurn, head, 0.0f, &layout);
    assert(Near(layout.angleDeg, 80.0f, 0.1f));
    assert(layout.pose.position.x > 5.0f);
}

}  // namespace

int main() {
    TestRemoveRoll();
    TestLayerShape();
    TestHitScreen();
    TestHitBar();
    TestGrab();
    TestTwoHandGrab();
    TestInteraction();
    TestSerialize();
    std::printf("test_screen_layout: ok\n");
    return 0;
}
