// Quest 3S 空間 UI（Canvas / HostPicker / Dock / Multi-Monitor Arc）のホスト単体テスト
#undef NDEBUG
#include <cassert>
#include <cmath>
#include <cstdio>
#include <vector>

#include "spatial_ui.h"

using namespace vellum::ui;

namespace {

void TestCanvasBasicDrawing() {
    Canvas canvas(128, 64);
    canvas.Clear({0, 0, 0, 0});
    assert(canvas.Pixels().size() == 128u * 64u * 4u);

    canvas.FillRoundedRect(10.0f, 10.0f, 40.0f, 20.0f, 6.0f, palette::kAccent);
    canvas.DrawText(16, 16, "Vellum", 2, palette::kInk);
    canvas.DrawIcon(IconKind::kMonitor, 90.0f, 32.0f, 20.0f, palette::kInk);

    // 何かピクセルが描かれていること（小文字・%・括弧も空白にならないこと）
    Canvas lowerCanvas(160, 32);
    lowerCanvas.Clear({0, 0, 0, 0});
    lowerCanvas.DrawText(4, 4, "vellum 100% (ok)", 2, palette::kInk);
    size_t lowerPixels = 0;
    for (size_t i = 3; i < lowerCanvas.Pixels().size(); i += 4) {
        if (lowerCanvas.Pixels()[i] > 0) ++lowerPixels;
    }
    assert(lowerPixels > 250);

    size_t nonZero = 0;
    for (size_t i = 3; i < canvas.Pixels().size(); i += 4) {
        if (canvas.Pixels()[i] > 0) {
            ++nonZero;
        }
    }
    assert(nonZero > 400);
}

void TestHostPickerHitAndRender() {
    HostPickerModel model;
    model.hosts.push_back({"USB Direct", "127.0.0.1", 9631, qvdp::kOsKindUnknown, true, false});
    model.hosts.push_back({"DESKTOP-WIN", "192.168.1.10", 9631, qvdp::kOsKindWindows, false, true});
    model.hosts.push_back({"MacBook-Pro", "192.168.1.25", 9631, qvdp::kOsKindMacOS, false, false});
    model.searchingLan = true;
    model.hoveredRow = 1;

    // 1 行目 (USB) の中心をクリック
    assert(HostPickerHitTest(model, 0.5f, (96.0f + 33.0f) / kHostCardHeight) == 0);
    // 2 行目 (WIN) の中心をクリック
    assert(HostPickerHitTest(model, 0.5f, (96.0f + 76.0f + 33.0f) / kHostCardHeight) == 1);
    // Recenter ボタン
    assert(HostPickerHitTest(model, 580.0f / kHostCardWidth, 44.0f / kHostCardHeight) ==
           kHostCardHitRecenter);
    // Close ボタン
    assert(HostPickerHitTest(model, 710.0f / kHostCardWidth, 44.0f / kHostCardHeight) ==
           kHostCardHitClose);
    // 範囲外
    assert(HostPickerHitTest(model, -0.1f, 0.5f) == kHostCardHitNone);

    Canvas canvas(kHostCardWidth, kHostCardHeight);
    RenderHostPicker(model, &canvas);
    assert(canvas.Pixels().size() == static_cast<size_t>(kHostCardWidth) * kHostCardHeight * 4);
}

void TestDockHitAndRender() {
    DockModel model;
    model.screenCount = 2;
    model.activeScreenIndex = 1;
    model.adjustExpanded = true;
    model.connected = true;
    model.videoActive = true;
    model.activeLayout.curve = 0.5f;
    model.activeLayout.angleDeg = 70.0f;
    model.activeLayout.distance = 4.0f;

    const float h = static_cast<float>(DockPixelHeight(true));
    // スライダー 0（Curve）の中央付近
    float frac = 0.0f;
    const DockControl hitCurve = DockHitTest(model, 495.0f / kDockWidth, 28.0f / h, &frac);
    assert(hitCurve == DockControl::kSliderCurve);
    assert(std::fabs(frac - 0.5f) < 0.02f);

    // メインバーの Screen 1 ボタン（index 0）
    const float barMidY = (240.0f + 56.0f) / h;
    assert(DockHitTest(model, 50.0f / kDockWidth, barMidY) == DockControl::kScreen0);
    // Screen 2 ボタン（index 1）
    assert(DockHitTest(model, 114.0f / kDockWidth, barMidY) == DockControl::kScreen1);

    Canvas canvas(kDockWidth, DockPixelHeight(true));
    RenderDock(model, &canvas);
    assert(canvas.Pixels().size() == static_cast<size_t>(kDockWidth) * DockPixelHeight(true) * 4);
}

void TestMultiScreenArcArrangement() {
    Posef head;
    head.position = {0.0f, 1.5f, 0.0f};
    // 軽く下向き（約 15°）でも目線高さへ水平スナップされること
    head.orientation = {-0.130526f, 0.0f, 0.0f, 0.991445f};

    std::vector<ScreenLayout> screens(3);
    screens[0].distance = 20.0f;
    screens[0].angleDeg = 80.0f;
    screens[1].distance = 50.0f;  // 異なる距離でも screen 0 の距離へ揃うこと
    screens[1].angleDeg = 80.0f;
    screens[2].distance = 1.0f;
    screens[2].angleDeg = 80.0f;
    const std::vector<float> aspects = {16.0f / 9.0f, 9.0f / 16.0f, 16.0f / 9.0f};
    ArrangeScreensArc(&screens, head, aspects, /*resetSecondarySize=*/true);

    // screen 0 が正面 (x ≈ 0)、screen 1（セカンド）が左 (x < 0)、screen 2 が右 (x > 0)
    assert(std::fabs(screens[0].pose.position.x) < 0.01f);
    assert(screens[1].pose.position.x < -1.0f);
    assert(screens[2].pose.position.x > 1.0f);
    // サブ画面は主画面の半分（80° → 40°）になること
    assert(std::fabs(screens[1].angleDeg - 40.0f) < 1e-3f);
    assert(std::fabs(screens[2].angleDeg - 40.0f) < 1e-3f);
    // すべて頭と同じ高さ (y ≈ 1.5m) かつ距離 20.0m の円弧上にあること
    for (const ScreenLayout& s : screens) {
        assert(std::fabs(s.distance - 20.0f) < 1e-4f);
        assert(std::fabs(s.pose.position.y - head.position.y) < 0.01f);
        const float dx = s.pose.position.x - head.position.x;
        const float dy = s.pose.position.y - head.position.y;
        const float dz = s.pose.position.z - head.position.z;
        assert(std::fabs(std::sqrt(dx * dx + dy * dy + dz * dz) - 20.0f) < 0.02f);
    }

    // Key ハッシュファイル名が決定的で 12 文字（8桁hex + ".txt"）であること
    const std::vector<uint8_t> key = {'D', 'I', 'S', 'P', '1'};
    const std::string fname = LayoutFileNameForKey(key);
    assert(fname.size() == 12 && fname.substr(8) == ".txt");
}

}  // namespace

int main() {
    TestCanvasBasicDrawing();
    TestHostPickerHitAndRender();
    TestDockHitAndRender();
    TestMultiScreenArcArrangement();
    std::printf("test_spatial_ui: ok\n");
    return 0;
}
