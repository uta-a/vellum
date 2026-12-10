#include "spatial_ui.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "net_protocol.h"

namespace vellum::ui {
namespace {

constexpr float kPi = 3.14159265358979323846f;

struct RectF {
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;

    bool Contains(float px, float py) const {
        return px >= x && px <= x + w && py >= y && py <= y + h;
    }
};

// Host Picker layout constants (px in 768x520)
constexpr RectF kHostRecenterRect{512.0f, 24.0f, 152.0f, 44.0f};
constexpr RectF kHostCloseRect{676.0f, 24.0f, 68.0f, 44.0f};
constexpr float kHostRowX = 28.0f;
constexpr float kHostRowW = 712.0f;
constexpr float kHostRowStartY = 96.0f;
constexpr float kHostRowH = 66.0f;
constexpr float kHostRowGap = 10.0f;

RectF HostRowRect(int row) {
    return {kHostRowX, kHostRowStartY + row * (kHostRowH + kHostRowGap), kHostRowW, kHostRowH};
}

// Dock layout constants (px in 960 x H)
constexpr float kDockDrawerH = 228.0f;
constexpr float kDockDrawerGap = 12.0f;
constexpr float kDockSliderTrackX0 = 230.0f;
constexpr float kDockSliderTrackX1 = 760.0f;
constexpr float kDockSliderMargin = 16.0f;

struct DockButtonSpec {
    DockControl control;
    RectF rect;
    IconKind icon;
    const char* label;
};

std::vector<DockButtonSpec> BuildDockMainButtons(int screenCount, float barY) {
    std::vector<DockButtonSpec> buttons;
    const float btnY = barY + 20.0f;
    const float btnH = 72.0f;
    float x = 22.0f;

    // Screen pills [1] [2] [3]
    const int count = std::clamp(screenCount, 1, qvdp::kMaxScreens);
    static const char* kScreenLabels[3] = {"1", "2", "3"};
    static const DockControl kScreenControls[3] = {
        DockControl::kScreen0, DockControl::kScreen1, DockControl::kScreen2};
    for (int i = 0; i < count; ++i) {
        buttons.push_back({kScreenControls[i], {x, btnY, 56.0f, btnH}, IconKind::kNone, kScreenLabels[i]});
        x += 64.0f;
    }
    x += 12.0f;

    if (count > 1) {
        buttons.push_back({DockControl::kAlignArc, {x, btnY, 108.0f, btnH}, IconKind::kAlign, "Align"});
        x += 116.0f;
    }
    buttons.push_back({DockControl::kRecenter, {x, btnY, 118.0f, btnH}, IconKind::kRecenter, "Center"});
    x += 126.0f;
    buttons.push_back({DockControl::kToggleAdjust, {x, btnY, 118.0f, btnH}, IconKind::kSliders, "Adjust"});
    x += 126.0f;
    buttons.push_back({DockControl::kToggleAudioMute, {x, btnY, 112.0f, btnH}, IconKind::kAudioOn, "Audio"});
    x += 120.0f;
    buttons.push_back({DockControl::kToggleHosts, {x, btnY, 112.0f, btnH}, IconKind::kHosts, "Hosts"});
    return buttons;
}

Quatf YawQuat(float radians) {
    const float half = radians * 0.5f;
    return {0.0f, std::sin(half), 0.0f, std::cos(half)};
}

Vec3f Sub(const Vec3f& a, const Vec3f& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3f Add(const Vec3f& a, const Vec3f& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }

}  // namespace

int HostPickerHitTest(const HostPickerModel& model, float u, float v) {
    if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f) {
        return kHostCardHitNone;
    }
    const float px = u * static_cast<float>(kHostCardWidth);
    const float py = v * static_cast<float>(kHostCardHeight);
    if (kHostRecenterRect.Contains(px, py)) {
        return kHostCardHitRecenter;
    }
    if (kHostCloseRect.Contains(px, py)) {
        return kHostCardHitClose;
    }
    const int rows = std::min(static_cast<int>(model.hosts.size()), kMaxHostCardRows);
    for (int i = 0; i < rows; ++i) {
        if (HostRowRect(i).Contains(px, py)) {
            return i;
        }
    }
    return kHostCardHitNone;
}

void RenderHostPicker(const HostPickerModel& model, Canvas* canvas) {
    canvas->Clear({0, 0, 0, 0});
    const float w = static_cast<float>(kHostCardWidth);
    const float h = static_cast<float>(kHostCardHeight);

    canvas->FillRoundedRect(2.0f, 2.0f, w - 4.0f, h - 4.0f, 22.0f, palette::kPanelBg);
    canvas->StrokeRoundedRect(2.0f, 2.0f, w - 4.0f, h - 4.0f, 22.0f, 2.0f, palette::kPanelBorder);

    // Header
    canvas->DrawIcon(IconKind::kMonitor, 50.0f, 46.0f, 26.0f, palette::kAccent);
    canvas->DrawText(78, 32, "Vellum", 4, palette::kInk);
    canvas->DrawText(238, 38, "Select Host", 3, palette::kInkMuted);

    // Recenter button
    const bool recHover = model.hoveredRow == kHostCardHitRecenter;
    canvas->FillRoundedRect(kHostRecenterRect.x, kHostRecenterRect.y, kHostRecenterRect.w,
                            kHostRecenterRect.h, 12.0f,
                            recHover ? palette::kSurfaceHover : palette::kSurface);
    canvas->DrawIcon(IconKind::kRecenter, kHostRecenterRect.x + 24.0f, kHostRecenterRect.y + 22.0f,
                     18.0f, palette::kInk);
    canvas->DrawText(static_cast<int>(kHostRecenterRect.x) + 42,
                     static_cast<int>(kHostRecenterRect.y) + 12, "Center", 3, palette::kInk);

    // Close button
    const bool closeHover = model.hoveredRow == kHostCardHitClose;
    canvas->FillRoundedRect(kHostCloseRect.x, kHostCloseRect.y, kHostCloseRect.w, kHostCloseRect.h,
                            12.0f, closeHover ? palette::kSurfaceHover : palette::kSurface);
    canvas->DrawTextCentered(kHostCloseRect.x + kHostCloseRect.w * 0.5f,
                             kHostCloseRect.y + kHostCloseRect.h * 0.5f, "X", 3, palette::kInk);

    // Host rows
    const int rows = std::min(static_cast<int>(model.hosts.size()), kMaxHostCardRows);
    for (int i = 0; i < rows; ++i) {
        const HostItem& item = model.hosts[i];
        const RectF r = HostRowRect(i);
        const bool hovered = model.hoveredRow == i;
        const Color bg = item.isConnected
                             ? palette::kAccentSoft
                             : (hovered ? palette::kSurfaceHover : palette::kSurface);
        canvas->FillRoundedRect(r.x, r.y, r.w, r.h, 14.0f, bg);
        if (item.isConnected || hovered) {
            canvas->StrokeRoundedRect(r.x, r.y, r.w, r.h, 14.0f, 2.0f,
                                      item.isConnected ? palette::kAccent : palette::kPanelBorder);
        }

        IconKind icon = IconKind::kWifi;
        const char* osTag = "LAN";
        if (item.isUsb) {
            icon = IconKind::kUsb;
            osTag = "USB";
        } else if (item.osKind == qvdp::kOsKindWindows) {
            icon = IconKind::kWindows;
            osTag = "WIN";
        } else if (item.osKind == qvdp::kOsKindMacOS) {
            icon = IconKind::kMac;
            osTag = "MAC";
        }

        canvas->DrawIcon(icon, r.x + 34.0f, r.y + r.h * 0.5f, 24.0f,
                         item.isConnected ? palette::kAccent : palette::kInk);
        canvas->DrawText(static_cast<int>(r.x) + 66, static_cast<int>(r.y) + 12,
                         item.label.substr(0, 24), 3, palette::kInk);
        char addrLine[64];
        std::snprintf(addrLine, sizeof(addrLine), "%s:%d", item.address.c_str(), item.port);
        canvas->DrawText(static_cast<int>(r.x) + 66, static_cast<int>(r.y) + 39, addrLine, 2,
                         palette::kInkMuted);

        // Right badge
        const float badgeX = r.x + r.w - 110.0f;
        canvas->FillRoundedRect(badgeX, r.y + 17.0f, 92.0f, 32.0f, 10.0f,
                                item.isConnected ? palette::kOk : palette::kSurfaceActive);
        canvas->DrawTextCentered(badgeX + 46.0f, r.y + 33.0f, item.isConnected ? "ACTIVE" : osTag, 2,
                                 item.isConnected ? palette::kAccentInk : palette::kInk);
    }

    // Footer status line
    const float footerY = h - 42.0f;
    const Color dotColor =
        model.hasError ? palette::kErr : (model.searchingLan ? palette::kWarn : palette::kOk);
    canvas->FillCircle(42.0f, footerY + 10.0f, 6.0f, dotColor);
    const std::string status = model.statusLine.empty()
                                   ? (model.searchingLan ? "Searching LAN..." : "Ready")
                                   : model.statusLine.substr(0, 48);
    canvas->DrawText(60, static_cast<int>(footerY), status, 2, palette::kInkMuted);
}

int DockPixelHeight(bool expanded) {
    return expanded ? kDockExpandedHeight : kDockCompactHeight;
}

DockControl DockHitTest(const DockModel& model, float u, float v, float* sliderFrac) {
    if (sliderFrac != nullptr) {
        *sliderFrac = 0.0f;
    }
    if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f) {
        return DockControl::kNone;
    }
    const float totalH = static_cast<float>(DockPixelHeight(model.adjustExpanded));
    const float px = u * static_cast<float>(kDockWidth);
    const float py = v * totalH;

    const float barY = model.adjustExpanded ? (kDockDrawerH + kDockDrawerGap) : 0.0f;

    // 1. Check expanded adjust drawer
    if (model.adjustExpanded && py < kDockDrawerH) {
        constexpr float kRowH = kDockDrawerH / 4.0f;
        const int row = std::clamp(static_cast<int>(py / kRowH), 0, 3);
        if (row == 3) {
            if (px >= kDockSliderTrackX0 - kDockSliderMargin &&
                px <= kDockSliderTrackX0 + 96.0f + kDockSliderMargin) {
                return DockControl::kToggleSharpen;
            }
            return DockControl::kNone;
        }
        if (px >= kDockSliderTrackX0 - kDockSliderMargin && px <= kDockSliderTrackX1 + kDockSliderMargin) {
            if (sliderFrac != nullptr) {
                *sliderFrac = std::clamp(
                    (px - kDockSliderTrackX0) / (kDockSliderTrackX1 - kDockSliderTrackX0), 0.0f, 1.0f);
            }
            switch (row) {
                case 0: return DockControl::kSliderCurve;
                case 1: return DockControl::kSliderSize;
                case 2: return DockControl::kSliderDistance;
            }
        }
        return DockControl::kNone;
    }

    // 2. Check main pill bar
    if (py >= barY) {
        const auto buttons = BuildDockMainButtons(model.screenCount, barY);
        for (const DockButtonSpec& b : buttons) {
            if (b.rect.Contains(px, py)) {
                return b.control;
            }
        }
    }
    return DockControl::kNone;
}

float DockSliderFractionFromU(float u) {
    const float px = u * static_cast<float>(kDockWidth);
    return std::clamp((px - kDockSliderTrackX0) / (kDockSliderTrackX1 - kDockSliderTrackX0), 0.0f,
                      1.0f);
}

float DockSliderValueFromFraction(DockControl control, float fraction) {
    const float f = std::clamp(fraction, 0.0f, 1.0f);
    const float barU = (static_cast<float>(kBarTrackX0) +
                        f * static_cast<float>(kBarTrackX1 - kBarTrackX0)) /
                       static_cast<float>(kBarPixelWidth);
    switch (control) {
        case DockControl::kSliderCurve:
            return SliderValueAt(BarControl::kCurve, barU);
        case DockControl::kSliderSize:
            return SliderValueAt(BarControl::kSize, barU);
        case DockControl::kSliderDistance:
            return SliderValueAt(BarControl::kDistance, barU);
        default:
            return 0.0f;
    }
}

void RenderDock(const DockModel& model, Canvas* canvas) {
    canvas->Clear({0, 0, 0, 0});
    const float w = static_cast<float>(kDockWidth);
    const float barY = model.adjustExpanded ? (kDockDrawerH + kDockDrawerGap) : 0.0f;

    // Expanded adjust drawer (Curve / Size / Dist / Sharp)
    if (model.adjustExpanded) {
        canvas->FillRoundedRect(2.0f, 2.0f, w - 4.0f, kDockDrawerH - 4.0f, 20.0f, palette::kPanelBg);
        canvas->StrokeRoundedRect(2.0f, 2.0f, w - 4.0f, kDockDrawerH - 4.0f, 20.0f, 2.0f,
                                  palette::kPanelBorder);

        constexpr float kRowH = kDockDrawerH / 4.0f;
        const char* labels[4] = {"Curve", "Size", "Dist", "Sharp"};
        const DockControl controls[4] = {DockControl::kSliderCurve, DockControl::kSliderSize,
                                         DockControl::kSliderDistance, DockControl::kToggleSharpen};
        const BarControl barMap[3] = {BarControl::kCurve, BarControl::kSize, BarControl::kDistance};

        for (int row = 0; row < 4; ++row) {
            const float cy = row * kRowH + kRowH * 0.5f;
            const bool isActive = model.active == controls[row];
            const bool isHover = model.hovered == controls[row];
            canvas->DrawText(32, static_cast<int>(cy) - 10, labels[row], 3,
                             (isActive || isHover) ? palette::kInk : palette::kInkMuted);

            char valBuf[32];
            if (row < 3) {
                const float frac = SliderFraction(barMap[row], model.activeLayout);
                const float knobX =
                    kDockSliderTrackX0 + frac * (kDockSliderTrackX1 - kDockSliderTrackX0);
                // Track
                canvas->FillRoundedRect(kDockSliderTrackX0, cy - 4.0f,
                                        kDockSliderTrackX1 - kDockSliderTrackX0, 8.0f, 4.0f,
                                        palette::kTrack);
                // Fill
                canvas->FillRoundedRect(kDockSliderTrackX0, cy - 4.0f, knobX - kDockSliderTrackX0,
                                        8.0f, 4.0f, palette::kAccent);
                // Knob
                canvas->FillCircle(knobX, cy, isActive ? 14.0f : (isHover ? 13.0f : 11.0f),
                                   palette::kInk);

                if (row == 0) {
                    std::snprintf(valBuf, sizeof(valBuf), "%d%%",
                                  static_cast<int>(std::lround(model.activeLayout.curve * 100.0f)));
                } else if (row == 1) {
                    std::snprintf(valBuf, sizeof(valBuf), "%d deg",
                                  static_cast<int>(std::lround(model.activeLayout.angleDeg)));
                } else {
                    std::snprintf(valBuf, sizeof(valBuf), "%.1fm", model.activeLayout.distance);
                }
                canvas->DrawText(790, static_cast<int>(cy) - 10, valBuf, 3, palette::kInk);
            } else {
                const bool on = model.activeLayout.sharpen;
                canvas->FillRoundedRect(kDockSliderTrackX0, cy - 16.0f, 96.0f, 32.0f, 16.0f,
                                        on ? palette::kAccent : palette::kSurface);
                canvas->DrawTextCentered(kDockSliderTrackX0 + 48.0f, cy, on ? "ON" : "OFF", 3,
                                         on ? palette::kAccentInk : palette::kInk);
            }
        }
    }

    // Main floating pill bar
    canvas->FillRoundedRect(2.0f, barY + 2.0f, w - 4.0f, kDockCompactHeight - 4.0f, 24.0f,
                            palette::kPanelBg);
    canvas->StrokeRoundedRect(2.0f, barY + 2.0f, w - 4.0f, kDockCompactHeight - 4.0f, 24.0f, 2.0f,
                              palette::kPanelBorder);

    const auto buttons = BuildDockMainButtons(model.screenCount, barY);
    for (const DockButtonSpec& b : buttons) {
        bool selected = false;
        if (b.control == DockControl::kScreen0 && model.activeScreenIndex == 0) selected = true;
        if (b.control == DockControl::kScreen1 && model.activeScreenIndex == 1) selected = true;
        if (b.control == DockControl::kScreen2 && model.activeScreenIndex == 2) selected = true;
        if (b.control == DockControl::kToggleAdjust && model.adjustExpanded) selected = true;
        if (b.control == DockControl::kToggleHosts && model.hostsOpen) selected = true;

        const bool hovered = model.hovered == b.control;
        const Color bg = selected ? palette::kAccent
                                  : (hovered ? palette::kSurfaceHover : palette::kSurface);
        const Color fg = selected ? palette::kAccentInk : palette::kInk;

        canvas->FillRoundedRect(b.rect.x, b.rect.y, b.rect.w, b.rect.h, 16.0f, bg);

        IconKind icon = b.icon;
        if (b.control == DockControl::kToggleAudioMute) {
            icon = model.audioMuted ? IconKind::kAudioMute : IconKind::kAudioOn;
        }
        if (icon != IconKind::kNone) {
            canvas->DrawIcon(icon, b.rect.x + b.rect.w * 0.5f, b.rect.y + 24.0f, 22.0f, fg);
            canvas->DrawTextCentered(b.rect.x + b.rect.w * 0.5f, b.rect.y + 54.0f, b.label, 2, fg);
        } else {
            canvas->DrawTextCentered(b.rect.x + b.rect.w * 0.5f, b.rect.y + b.rect.h * 0.5f,
                                     b.label, 4, fg);
        }
    }

    // Right status indicator
    const float statusX = w - 108.0f;
    const float statusCy = barY + kDockCompactHeight * 0.5f;
    const Color dot = model.hasError ? palette::kErr : (model.connected ? palette::kOk : palette::kWarn);
    canvas->FillCircle(statusX, statusCy, 6.5f, dot);
    const std::string badge = model.statusBadge.empty()
                                  ? (model.connected ? (model.videoActive ? "HEVC" : "TILE") : "WAIT")
                                  : model.statusBadge.substr(0, 6);
    canvas->DrawText(static_cast<int>(statusX) + 16, static_cast<int>(statusCy) - 8, badge, 2,
                     palette::kInkMuted);
}

std::string LayoutFileNameForKey(const std::vector<uint8_t>& key) {
    const uint32_t hash = qvdp::Fnv1a(key.data(), key.size());
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%08x.txt", hash);
    return buf;
}

float ComputeSecondaryAngleDeg(float mainAngleDeg, float /*mainAspect*/, float /*subAspect*/) {
    // サブモニタは主画面の半分（既定 80° → 40°）を基準サイズとする
    return std::clamp(mainAngleDeg * 0.5f, kMinAngleDeg, kMaxAngleDeg);
}

ScreenLayout ComputeAdjacentLayout(const std::vector<ScreenLayout>& existing,
                                   const ScreenLayout& base, const Vec3f& head,
                                   float mainAspect, float subAspect) {
    ScreenLayout out = base;
    if (existing.empty()) {
        return out;
    }
    // 基準画面（existing[0]）の前方方向を基準に、最も左にある画面（+yaw が最大）を選ぶ
    const Vec3f refFwd = Rotate(existing[0].pose.orientation, {0.0f, 0.0f, -1.0f});
    const float baseYaw = std::atan2(-refFwd.x, -refFwd.z);
    size_t leftmostIdx = 0;
    float maxRelYaw = -1e9f;
    for (size_t i = 0; i < existing.size(); ++i) {
        const Vec3f rel = Sub(existing[i].pose.position, head);
        float yaw = std::atan2(-rel.x, -rel.z) - baseYaw;
        while (yaw > kPi) yaw -= 2.0f * kPi;
        while (yaw < -kPi) yaw += 2.0f * kPi;
        if (yaw > maxRelYaw) {
            maxRelYaw = yaw;
            leftmostIdx = i;
        }
    }

    const ScreenLayout& ref = existing[leftmostIdx];
    out.distance = ref.distance;
    out.angleDeg = ComputeSecondaryAngleDeg(existing[0].angleDeg, mainAspect, subAspect);
    out.curve = ref.curve;
    out.sharpen = ref.sharpen;

    // 左隣は +yaw 方向
    const float gapDeg = 2.5f;
    const float deltaYawRad = +((ref.angleDeg * 0.5f + out.angleDeg * 0.5f + gapDeg) * kPi / 180.0f);
    const Quatf yawRot = YawQuat(deltaYawRad);
    const Vec3f relPos = Sub(ref.pose.position, head);
    out.pose.position = Add(head, Rotate(yawRot, relPos));
    out.pose.orientation = RemoveRoll(Multiply(yawRot, ref.pose.orientation));
    return out;
}

void ArrangeScreensArc(std::vector<ScreenLayout>* layouts, const Posef& head,
                       const std::vector<float>& aspects, bool resetSecondarySize) {
    if (layouts == nullptr || layouts->empty()) {
        return;
    }
    const size_t n = layouts->size();
    const float gapDeg = 2.5f;

    // Dock は画面の下側にあるため、Dock の Center / Align を軽く見下ろして押したときに
    // 画面全体が下に沈まないよう、±30° 以内のピッチは水平（目線高さ）へスナップする。
    // 寝転がって天井を見上げている場合（|pitch| >= 30°）はピッチを保つ。
    Posef alignedHead = head;
    const Vec3f headFwd = Rotate(head.orientation, {0.0f, 0.0f, -1.0f});
    const float horiz = std::hypot(headFwd.x, headFwd.z);
    if (horiz > 1e-4f) {
        const float pitchRad = std::atan2(headFwd.y, horiz);
        constexpr float kLevelSnapRad = 30.0f * kPi / 180.0f;
        if (std::fabs(pitchRad) < kLevelSnapRad) {
            const float yaw = std::atan2(-headFwd.x, -headFwd.z);
            alignedHead.orientation = YawQuat(yaw);
        }
    }

    const float mainAspect = !aspects.empty() ? aspects[0] : 0.0f;
    if (resetSecondarySize) {
        for (size_t i = 1; i < n; ++i) {
            const float subAspect = i < aspects.size() ? aspects[i] : 0.0f;
            (*layouts)[i].angleDeg =
                ComputeSecondaryAngleDeg((*layouts)[0].angleDeg, mainAspect, subAspect);
        }
    }

    // 主画面（screen 0）をプレイヤーの正面（yaw = 0°）へ置き、全画面を同じ円弧距離に揃える。
    // 2 画面: [1: 左] [0: 正面]
    // 3 画面: [1: 左] [0: 正面] [2: 右]
    const float refDist =
        std::clamp((*layouts)[0].distance, kMinDistance, kMaxDistance);
    ScreenLayout centerRef = (*layouts)[0];
    centerRef.distance = refDist;
    RecenterLayout(&centerRef, alignedHead);
    const Vec3f baseRelPos = Sub(centerRef.pose.position, alignedHead.position);

    std::vector<float> yawDegs(n, 0.0f);
    float leftEdgeDeg = +(*layouts)[0].angleDeg * 0.5f;   // 左側は +yaw 方向
    float rightEdgeDeg = -(*layouts)[0].angleDeg * 0.5f;  // 右側は -yaw 方向
    for (size_t i = 1; i < n; ++i) {
        const float half = (*layouts)[i].angleDeg * 0.5f;
        if (i % 2 == 1) {
            // 奇数インデックス（screen 1 など）は左側（+yaw）へ並べる
            yawDegs[i] = leftEdgeDeg + gapDeg + half;
            leftEdgeDeg += (gapDeg + (*layouts)[i].angleDeg);
        } else {
            // 偶数インデックス（screen 2 など）は右側（-yaw）へ並べる
            yawDegs[i] = rightEdgeDeg - gapDeg - half;
            rightEdgeDeg -= (gapDeg + (*layouts)[i].angleDeg);
        }
    }

    for (size_t i = 0; i < n; ++i) {
        ScreenLayout& s = (*layouts)[i];
        s.distance = refDist;
        const Quatf yawRot = YawQuat(yawDegs[i] * kPi / 180.0f);
        s.pose.position = Add(alignedHead.position, Rotate(yawRot, baseRelPos));
        s.pose.orientation = RemoveRoll(Multiply(yawRot, centerRef.pose.orientation));
    }
}

}  // namespace vellum::ui
