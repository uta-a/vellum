#include "screen_layout.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace {

constexpr float kPi = 3.14159265358979f;
constexpr float kDegToRad = kPi / 180.0f;
// 画面の縦横比が分からない・壊れているときに使う値
constexpr float kFallbackAspect = 16.0f / 9.0f;
// 保存された位置として受け付ける範囲（LOCAL space の原点からの各成分、m）
constexpr float kMaxSavedCoordinate = 1000.0f;
constexpr int kLayoutVersion = 1;

Vec3f Add(const Vec3f& a, const Vec3f& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3f Sub(const Vec3f& a, const Vec3f& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3f Scale(const Vec3f& v, float s) { return {v.x * s, v.y * s, v.z * s}; }
float Length(const Vec3f& v) { return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); }

Quatf Conjugate(const Quatf& q) { return {-q.x, -q.y, -q.z, q.w}; }

Quatf AxisAngleY(float angle) { return {0.0f, std::sin(angle * 0.5f), 0.0f, std::cos(angle * 0.5f)}; }

float SafeAspect(float aspect) {
    return (std::isfinite(aspect) && aspect > 0.0f) ? aspect : kFallbackAspect;
}

bool SameLayout(const ScreenLayout& a, const ScreenLayout& b) {
    return a.pose.position.x == b.pose.position.x && a.pose.position.y == b.pose.position.y &&
           a.pose.position.z == b.pose.position.z && a.pose.orientation.x == b.pose.orientation.x &&
           a.pose.orientation.y == b.pose.orientation.y && a.pose.orientation.z == b.pose.orientation.z &&
           a.pose.orientation.w == b.pose.orientation.w && a.distance == b.distance &&
           a.angleDeg == b.angleDeg && a.curve == b.curve && a.sharpen == b.sharpen;
}

float Clamp01(float v) { return std::min(std::max(v, 0.0f), 1.0f); }

float TrackFraction(float u) {
    const float px = u * static_cast<float>(kBarPixelWidth);
    return Clamp01((px - static_cast<float>(kBarTrackX0)) / static_cast<float>(kBarTrackX1 - kBarTrackX0));
}

std::string Trim(const std::string& text) {
    const char* spaces = " \t\r\n";
    const size_t begin = text.find_first_not_of(spaces);
    if (begin == std::string::npos) {
        return std::string();
    }
    const size_t end = text.find_last_not_of(spaces);
    return text.substr(begin, end - begin + 1);
}

bool ParseFloat(const std::string& text, float* value) {
    if (text.empty()) {
        return false;
    }
    char* end = nullptr;
    const float parsed = std::strtof(text.c_str(), &end);
    if (end == text.c_str() || *end != '\0' || !std::isfinite(parsed)) {
        return false;
    }
    *value = parsed;
    return true;
}

}  // namespace

Vec3f Rotate(const Quatf& q, const Vec3f& v) {
    // v' = v + 2w(u×v) + 2u×(u×v)、u = (x, y, z)（layer_viewer.cpp の RotateVector と同じ）
    const float tx = 2.0f * (q.y * v.z - q.z * v.y);
    const float ty = 2.0f * (q.z * v.x - q.x * v.z);
    const float tz = 2.0f * (q.x * v.y - q.y * v.x);
    return {v.x + q.w * tx + (q.y * tz - q.z * ty), v.y + q.w * ty + (q.z * tx - q.x * tz),
            v.z + q.w * tz + (q.x * ty - q.y * tx)};
}

Quatf Multiply(const Quatf& a, const Quatf& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

Posef Multiply(const Posef& a, const Posef& b) {
    Posef result;
    result.orientation = Multiply(a.orientation, b.orientation);
    result.position = Add(a.position, Rotate(a.orientation, b.position));
    return result;
}

Posef Inverse(const Posef& p) {
    Posef result;
    result.orientation = Conjugate(p.orientation);
    result.position = Scale(Rotate(result.orientation, p.position), -1.0f);
    return result;
}

Quatf RemoveRoll(const Quatf& q) {
    // yaw（Y 軸）で回してから、その横軸（X 軸）で pitch だけ起こした回転の -Z が forward になる
    const Vec3f forward = Rotate(q, {0.0f, 0.0f, -1.0f});
    const float horizontal = std::hypot(forward.x, forward.z);
    float yaw = 0.0f;
    if (horizontal > 1e-4f) {
        yaw = std::atan2(-forward.x, -forward.z);
    } else {
        // 真上なら +Y 軸は (sin yaw, 0, cos yaw)、真下なら (-sin yaw, 0, -cos yaw) を向く
        const Vec3f up = Rotate(q, {0.0f, 1.0f, 0.0f});
        yaw = forward.y > 0.0f ? std::atan2(up.x, up.z) : std::atan2(-up.x, -up.z);
    }
    const float pitch = std::atan2(forward.y, horizontal);
    const Quatf pitchQ = {std::sin(pitch * 0.5f), 0.0f, 0.0f, std::cos(pitch * 0.5f)};
    return Multiply(AxisAngleY(yaw), pitchQ);
}

float ScreenWidth(const ScreenLayout& layout) {
    return layout.distance * layout.angleDeg * kDegToRad;
}

float ScreenHeight(const ScreenLayout& layout, float aspect) {
    return ScreenWidth(layout) / SafeAspect(aspect);
}

LayerShape ComputeLayerShape(const ScreenLayout& layout, float aspect, bool allowCylinder) {
    LayerShape shape;
    shape.width = ScreenWidth(layout);
    shape.height = ScreenHeight(layout, aspect);
    if (allowCylinder && layout.curve > kFlatCurve) {
        const Vec3f forward = Rotate(layout.pose.orientation, {0.0f, 0.0f, -1.0f});
        shape.cylinder = true;
        shape.radius = layout.distance / layout.curve;
        shape.centralAngle = shape.width / shape.radius;
        shape.pose.orientation = layout.pose.orientation;
        shape.pose.position = Sub(layout.pose.position, Scale(forward, shape.radius));
        return shape;
    }
    shape.cylinder = false;
    shape.pose = layout.pose;
    return shape;
}

void RecenterLayout(ScreenLayout* layout, const Posef& head) {
    layout->pose.orientation = RemoveRoll(head.orientation);
    layout->pose.position =
        Add(head.position, Rotate(layout->pose.orientation, {0.0f, 0.0f, -layout->distance}));
}

void SetLayoutDistance(ScreenLayout* layout, const Vec3f& head, float distance) {
    distance = std::min(std::max(distance, kMinDistance), kMaxDistance);
    Vec3f direction = Sub(layout->pose.position, head);
    const float length = Length(direction);
    if (length > 1e-4f) {
        direction = Scale(direction, 1.0f / length);
    } else {
        direction = Rotate(layout->pose.orientation, {0.0f, 0.0f, -1.0f});
    }
    layout->pose.position = Add(head, Scale(direction, distance));
    layout->distance = distance;
}

Ray MakeAimRay(const Posef& aim) {
    Ray ray;
    ray.origin = aim.position;
    Vec3f direction = Rotate(aim.orientation, {0.0f, 0.0f, -1.0f});
    const float length = Length(direction);
    ray.direction = length > 1e-6f ? Scale(direction, 1.0f / length) : Vec3f{0.0f, 0.0f, -1.0f};
    return ray;
}

RayHit HitQuad(const Posef& pose, float width, float height, const Ray& ray, bool bounded) {
    RayHit result;
    const Quatf inverse = Conjugate(pose.orientation);
    const Vec3f origin = Rotate(inverse, Sub(ray.origin, pose.position));
    const Vec3f direction = Rotate(inverse, ray.direction);
    if (std::fabs(direction.z) < 1e-6f) {
        return result;
    }
    const float t = -origin.z / direction.z;
    if (!(t > 0.0f)) {
        return result;
    }
    const float x = origin.x + t * direction.x;
    const float y = origin.y + t * direction.y;
    if (bounded && (std::fabs(x) > width * 0.5f || std::fabs(y) > height * 0.5f)) {
        return result;
    }
    result.hit = true;
    result.t = t;
    result.point = Add(ray.origin, Scale(ray.direction, t));
    result.facing = pose.orientation;
    result.x = x;
    result.y = y;
    return result;
}

RayHit HitScreen(const LayerShape& shape, const Ray& ray) {
    if (!shape.cylinder) {
        return HitQuad(shape.pose, shape.width, shape.height, ray, true);
    }
    RayHit result;
    // 円筒の軸は pose の Y 軸。半径が数百 m になりうるので double で解く
    const Quatf inverse = Conjugate(shape.pose.orientation);
    const Vec3f o = Rotate(inverse, Sub(ray.origin, shape.pose.position));
    const Vec3f d = Rotate(inverse, ray.direction);
    const double ox = o.x, oy = o.y, oz = o.z;
    const double dx = d.x, dy = d.y, dz = d.z;
    const double r = shape.radius;
    const double a = dx * dx + dz * dz;
    if (a < 1e-12) {
        return result;
    }
    const double b = 2.0 * (ox * dx + oz * dz);
    const double c = ox * ox + oz * oz - r * r;
    const double discriminant = b * b - 4.0 * a * c;
    if (discriminant < 0.0) {
        return result;
    }
    const double root = std::sqrt(discriminant);
    const double candidates[2] = {(-b - root) / (2.0 * a), (-b + root) / (2.0 * a)};
    for (const double t : candidates) {
        if (!(t > 1e-6)) {
            continue;
        }
        const double px = ox + t * dx;
        const double py = oy + t * dy;
        const double pz = oz + t * dz;
        // 画面の中心は軸から -Z 方向。そこから右（+X）へ回る角度
        const double theta = std::atan2(px, -pz);
        if (std::fabs(theta) > shape.centralAngle * 0.5 || std::fabs(py) > shape.height * 0.5) {
            continue;
        }
        result.hit = true;
        result.t = static_cast<float>(t);
        result.point = Add(ray.origin, Scale(ray.direction, static_cast<float>(t)));
        // 軸の方を向く法線。Y 軸まわりに -θ 回すと +Z が (-sinθ, 0, cosθ) になる
        result.facing = Multiply(shape.pose.orientation, AxisAngleY(static_cast<float>(-theta)));
        result.x = static_cast<float>(r * theta);
        result.y = static_cast<float>(py);
        return result;
    }
    return result;
}

Posef AttachedQuadPose(const ScreenLayout& layout, float aspect, float quadHeight, float gap, bool above) {
    const float offset = ScreenHeight(layout, aspect) * 0.5f + gap + quadHeight * 0.5f;
    const Vec3f up = Rotate(layout.pose.orientation, {0.0f, 1.0f, 0.0f});
    Posef pose;
    pose.orientation = layout.pose.orientation;
    pose.position = Add(layout.pose.position, Scale(up, above ? offset : -offset));
    return pose;
}

BarGeometry ComputeBarGeometry(const ScreenLayout& layout, float aspect) {
    const float screenWidth = ScreenWidth(layout);
    BarGeometry bar;
    bar.width = screenWidth * kBarWidthRatio;
    bar.height = bar.width * static_cast<float>(kBarPixelHeight) / static_cast<float>(kBarPixelWidth);
    bar.pose = AttachedQuadPose(layout, aspect, bar.height, screenWidth * kBarGapRatio, true);
    return bar;
}

BarControl BarControlAt(float u, float v) {
    if (!(u >= 0.0f && u <= 1.0f && v >= 0.0f && v <= 1.0f)) {
        return BarControl::kNone;
    }
    const float px = u * static_cast<float>(kBarPixelWidth);
    if (px < static_cast<float>(kBarTrackX0 - kBarTrackMargin) ||
        px > static_cast<float>(kBarTrackX1 + kBarTrackMargin)) {
        return BarControl::kNone;
    }
    const int row = std::min(static_cast<int>(v * static_cast<float>(kBarRows)), kBarRows - 1);
    return static_cast<BarControl>(row);
}

void BarUv(const BarGeometry& bar, float x, float y, float* u, float* v) {
    *u = bar.width > 0.0f ? x / bar.width + 0.5f : 0.5f;
    *v = bar.height > 0.0f ? 0.5f - y / bar.height : 0.5f;
}

float SliderValueAt(BarControl control, float u) {
    const float f = TrackFraction(u);
    switch (control) {
        case BarControl::kCurve:
            return f;
        case BarControl::kSize:
            return kMinAngleDeg + f * (kMaxAngleDeg - kMinAngleDeg);
        case BarControl::kDistance:
            // 近い側を細かく合わせられるよう対数で割り当てる
            return std::exp(std::log(kMinDistance) + f * (std::log(kMaxDistance) - std::log(kMinDistance)));
        default:
            return 0.0f;
    }
}

float SliderFraction(BarControl control, const ScreenLayout& layout) {
    switch (control) {
        case BarControl::kCurve:
            return Clamp01(layout.curve);
        case BarControl::kSize:
            return Clamp01((layout.angleDeg - kMinAngleDeg) / (kMaxAngleDeg - kMinAngleDeg));
        case BarControl::kDistance:
            return Clamp01((std::log(layout.distance) - std::log(kMinDistance)) /
                           (std::log(kMaxDistance) - std::log(kMinDistance)));
        default:
            return 0.0f;
    }
}

void ApplySliderValue(BarControl control, float value, const Vec3f& head, ScreenLayout* layout) {
    switch (control) {
        case BarControl::kCurve:
            layout->curve = Clamp01(value);
            break;
        case BarControl::kSize:
            layout->angleDeg = std::min(std::max(value, kMinAngleDeg), kMaxAngleDeg);
            break;
        case BarControl::kDistance:
            SetLayoutDistance(layout, head, value);
            break;
        default:
            break;
    }
}

GrabState BeginGrab(const Posef& controller, const Posef& screen) {
    GrabState grab;
    grab.relative = Multiply(Inverse(controller), screen);
    return grab;
}

Posef GrabbedScreenPose(const GrabState& grab, const Posef& controller) {
    Posef pose = Multiply(controller, grab.relative);
    pose.orientation = RemoveRoll(pose.orientation);
    return pose;
}

void PushGrab(GrabState* grab, const Posef& controller, const Vec3f& head, float meters) {
    GrabState candidate = *grab;
    candidate.relative.position.z -= meters;
    const float before = Length(Sub(Multiply(controller, grab->relative).position, head));
    const float after = Length(Sub(Multiply(controller, candidate.relative).position, head));
    const bool inRange = after >= kMinDistance && after <= kMaxDistance;
    const bool towardRange = (before < kMinDistance && after > before) || (before > kMaxDistance && after < before);
    if (inRange || towardRange) {
        *grab = candidate;
    }
}

Posef MakeMidHandPose(const Posef& hand0, const Posef& hand1) {
    Posef mid;
    mid.position = {(hand0.position.x + hand1.position.x) * 0.5f,
                    (hand0.position.y + hand1.position.y) * 0.5f,
                    (hand0.position.z + hand1.position.z) * 0.5f};
    const Vec3f f0 = Rotate(hand0.orientation, {0.0f, 0.0f, -1.0f});
    const Vec3f f1 = Rotate(hand1.orientation, {0.0f, 0.0f, -1.0f});
    Vec3f fwd = Add(f0, f1);
    const float len = Length(fwd);
    if (len < 1e-4f) {
        mid.orientation = RemoveRoll(hand0.orientation);
        return mid;
    }
    fwd = Scale(fwd, 1.0f / len);
    const float horizontal = std::hypot(fwd.x, fwd.z);
    const float yaw = horizontal > 1e-4f ? std::atan2(-fwd.x, -fwd.z) : 0.0f;
    const float pitch = std::atan2(fwd.y, horizontal);
    const Quatf pitchQ = {std::sin(pitch * 0.5f), 0.0f, 0.0f, std::cos(pitch * 0.5f)};
    mid.orientation = Multiply(AxisAngleY(yaw), pitchQ);
    return mid;
}

TwoHandGrabState BeginTwoHandGrab(const Posef& hand0, const Posef& hand1, const ScreenLayout& layout) {
    TwoHandGrabState state;
    const Posef mid = MakeMidHandPose(hand0, hand1);
    state.midGrab = BeginGrab(mid, layout.pose);
    // 両手がほぼくっついた状態から広げても急拡大しないよう最小分母を設ける
    state.startHandDist = std::max(Length(Sub(hand1.position, hand0.position)), 0.08f);
    state.startAngleDeg = layout.angleDeg;
    return state;
}

void UpdateTwoHandGrab(TwoHandGrabState* state, const Posef& hand0, const Posef& hand1,
                       const Vec3f& head, float pushMeters, ScreenLayout* layout) {
    if (state == nullptr || layout == nullptr) {
        return;
    }
    const Posef mid = MakeMidHandPose(hand0, hand1);
    if (std::fabs(pushMeters) > 1e-6f) {
        PushGrab(&state->midGrab, mid, head, pushMeters);
    }
    layout->pose = GrabbedScreenPose(state->midGrab, mid);
    const float curDist = Length(Sub(hand1.position, hand0.position));
    const float scale = curDist / std::max(state->startHandDist, 0.08f);
    layout->angleDeg = std::clamp(state->startAngleDeg * scale, kMinAngleDeg, kMaxAngleDeg);
    layout->distance = std::clamp(Length(Sub(layout->pose.position, head)), kMinDistance, kMaxDistance);
}

bool ScreenInteraction::Update(ScreenLayout* layout, float aspect, bool allowCylinder, const Vec3f& head,
                               const HandInput hands[2], float dtSeconds, int64_t nowMicros) {
    const ScreenLayout before = *layout;

    // トリガーのヒステリシス（0.6 を超えたら押下、0.4 を下回ったら離す）
    bool pressed[2] = {false, false};
    for (int i = 0; i < 2; ++i) {
        const bool was = triggerDown_[i];
        const bool down = hands[i].active &&
                          (was ? hands[i].trigger >= kTriggerRelease : hands[i].trigger > kTriggerPress);
        pressed[i] = down && !was;
        triggerDown_[i] = down;
    }

    if (mode_ != Mode::kSlider) {
        bar_ = ComputeBarGeometry(*layout, aspect);
    }

    // 続いている操作
    if (mode_ != Mode::kIdle && !triggerDown_[owner_]) {
        if (mode_ == Mode::kGrab) {
            // 離したら、今の頭の位置から画面中心までを新しい距離にする
            SetLayoutDistance(layout, head, Length(Sub(layout->pose.position, head)));
        }
        mode_ = Mode::kIdle;
        owner_ = -1;
        control_ = BarControl::kNone;
    } else if (mode_ == Mode::kGrab) {
        const HandInput& hand = hands[owner_];
        const float stick = hand.stickY;
        if (std::fabs(stick) > kStickDeadzone && dtSeconds > 0.0f) {
            const float amount = (std::fabs(stick) - kStickDeadzone) / (1.0f - kStickDeadzone);
            PushGrab(&grab_, hand.aim, head, (stick > 0.0f ? amount : -amount) * kPushSpeed * dtSeconds);
        }
        layout->pose = GrabbedScreenPose(grab_, hand.aim);
    } else if (mode_ == Mode::kSlider) {
        const RayHit hit = HitQuad(bar_.pose, bar_.width, bar_.height, MakeAimRay(hands[owner_].aim), false);
        if (hit.hit) {
            float u = 0.0f;
            float v = 0.0f;
            BarUv(bar_, hit.x, hit.y, &u, &v);
            ApplySliderValue(control_, SliderValueAt(control_, u), head, layout);
        }
    }

    // 新しい操作の開始。操作バーを画面より優先する
    if (mode_ == Mode::kIdle) {
        for (int i = 0; i < 2; ++i) {
            if (!pressed[i]) {
                continue;
            }
            const Ray ray = MakeAimRay(hands[i].aim);
            if (barVisible_) {
                const RayHit barHit = HitQuad(bar_.pose, bar_.width, bar_.height, ray, true);
                if (barHit.hit) {
                    float u = 0.0f;
                    float v = 0.0f;
                    BarUv(bar_, barHit.x, barHit.y, &u, &v);
                    const BarControl control = BarControlAt(u, v);
                    if (control == BarControl::kSharpen) {
                        layout->sharpen = !layout->sharpen;
                    } else if (control != BarControl::kNone) {
                        mode_ = Mode::kSlider;
                        owner_ = i;
                        control_ = control;
                        ApplySliderValue(control, SliderValueAt(control, u), head, layout);
                    }
                    break;
                }
            }
            const RayHit screenHit = HitScreen(ComputeLayerShape(*layout, aspect, allowCylinder), ray);
            if (screenHit.hit) {
                mode_ = Mode::kGrab;
                owner_ = i;
                grab_ = BeginGrab(hands[i].aim, layout->pose);
                break;
            }
        }
    }

    if (mode_ != Mode::kSlider) {
        bar_ = ComputeBarGeometry(*layout, aspect);
    }

    // カーソルと、操作バーの表示・非表示
    const LayerShape shape = ComputeLayerShape(*layout, aspect, allowCylinder);
    bool hovering = mode_ != Mode::kIdle;
    hovered_ = BarControl::kNone;
    for (int i = 0; i < 2; ++i) {
        cursors_[i] = CursorInfo{};
        if (!hands[i].active) {
            continue;
        }
        const Ray ray = MakeAimRay(hands[i].aim);
        RayHit hit;
        if (barVisible_) {
            hit = HitQuad(bar_.pose, bar_.width, bar_.height, ray, true);
            if (hit.hit) {
                float u = 0.0f;
                float v = 0.0f;
                BarUv(bar_, hit.x, hit.y, &u, &v);
                const BarControl control = BarControlAt(u, v);
                if (control != BarControl::kNone) {
                    hovered_ = control;
                }
            }
        }
        if (!hit.hit) {
            hit = HitScreen(shape, ray);
        }
        if (hit.hit) {
            hovering = true;
            cursors_[i].visible = true;
            cursors_[i].position = hit.point;
            cursors_[i].facing = hit.facing;
            cursors_[i].distance = hit.t;
        }
    }
    if (hovering) {
        barVisible_ = true;
        lastHoverMicros_ = nowMicros;
    } else if (barVisible_ && nowMicros - lastHoverMicros_ >= kBarHideAfterMicros) {
        barVisible_ = false;
    }

    return !SameLayout(before, *layout);
}

std::string SerializeLayout(const ScreenLayout& layout) {
    char buffer[512];
    std::snprintf(buffer, sizeof(buffer),
                  "version=%d\n"
                  "pos_x=%.9g\npos_y=%.9g\npos_z=%.9g\n"
                  "rot_x=%.9g\nrot_y=%.9g\nrot_z=%.9g\nrot_w=%.9g\n"
                  "distance=%.9g\nangle=%.9g\ncurve=%.9g\nsharpen=%d\n",
                  kLayoutVersion, layout.pose.position.x, layout.pose.position.y, layout.pose.position.z,
                  layout.pose.orientation.x, layout.pose.orientation.y, layout.pose.orientation.z,
                  layout.pose.orientation.w, layout.distance, layout.angleDeg, layout.curve,
                  layout.sharpen ? 1 : 0);
    return buffer;
}

bool ParseLayout(const std::string& text, const ScreenLayout& defaults, ScreenLayout* out) {
    *out = defaults;

    // 読めた値だけを入れる（無い・壊れた項目は false のまま）
    enum Key { kVersion, kPosX, kPosY, kPosZ, kRotX, kRotY, kRotZ, kRotW, kDistance, kAngle, kCurve, kSharpen,
               kKeyCount };
    static const char* const kNames[kKeyCount] = {"version", "pos_x", "pos_y", "pos_z", "rot_x", "rot_y",
                                                  "rot_z",   "rot_w", "distance", "angle", "curve", "sharpen"};
    float values[kKeyCount] = {};
    bool found[kKeyCount] = {};

    size_t start = 0;
    while (start <= text.size()) {
        size_t end = text.find('\n', start);
        if (end == std::string::npos) {
            end = text.size();
        }
        const std::string line = text.substr(start, end - start);
        start = end + 1;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        const std::string key = Trim(line.substr(0, eq));
        const std::string value = Trim(line.substr(eq + 1));
        for (int k = 0; k < kKeyCount; ++k) {
            if (key == kNames[k]) {
                float parsed = 0.0f;
                if (ParseFloat(value, &parsed)) {
                    values[k] = parsed;
                    found[k] = true;
                }
                break;
            }
        }
    }

    // 知らない版の形式は丸ごと既定に戻す
    if (!found[kVersion] || values[kVersion] != static_cast<float>(kLayoutVersion)) {
        return false;
    }
    if (found[kDistance] && values[kDistance] >= kMinDistance && values[kDistance] <= kMaxDistance) {
        out->distance = values[kDistance];
    }
    if (found[kAngle] && values[kAngle] >= kMinAngleDeg && values[kAngle] <= kMaxAngleDeg) {
        out->angleDeg = values[kAngle];
    }
    if (found[kCurve] && values[kCurve] >= 0.0f && values[kCurve] <= 1.0f) {
        out->curve = values[kCurve];
    }
    if (found[kSharpen] && (values[kSharpen] == 0.0f || values[kSharpen] == 1.0f)) {
        out->sharpen = values[kSharpen] == 1.0f;
    }

    for (int k = kPosX; k <= kRotW; ++k) {
        if (!found[k]) {
            return false;
        }
    }
    const Vec3f position = {values[kPosX], values[kPosY], values[kPosZ]};
    if (std::fabs(position.x) > kMaxSavedCoordinate || std::fabs(position.y) > kMaxSavedCoordinate ||
        std::fabs(position.z) > kMaxSavedCoordinate) {
        return false;
    }
    Quatf orientation = {values[kRotX], values[kRotY], values[kRotZ], values[kRotW]};
    const float norm = std::sqrt(orientation.x * orientation.x + orientation.y * orientation.y +
                                 orientation.z * orientation.z + orientation.w * orientation.w);
    if (!(norm >= 0.5f && norm <= 2.0f)) {
        return false;
    }
    orientation = {orientation.x / norm, orientation.y / norm, orientation.z / norm, orientation.w / norm};
    out->pose.position = position;
    out->pose.orientation = RemoveRoll(orientation);
    return true;
}
