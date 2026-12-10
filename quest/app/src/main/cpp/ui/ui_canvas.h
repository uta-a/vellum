#pragma once

#include <cstdint>
#include <string>
#include <vector>

// Quest 3S 空間 UI（ドック・ホスト選択カード）用の OS 非依存 RGBA8 ソフトウェアキャンバス。
// GL のテクスチャ行順（下から上）で直接書き込み、角丸矩形・円・ベクターアイコン・英語テキストを
// アンチエイリアス付きで描画する。ホスト上の単体テストからもそのまま呼べる。

namespace vellum::ui {

struct Color {
    uint8_t r = 0;
    uint8_t g = 0;
    uint8_t b = 0;
    uint8_t a = 255;
};

// Vellum 2.0 空間 UI パレット（Desktop UI と統一）
namespace palette {
constexpr Color kPanelBg{20, 22, 26, 238};
constexpr Color kPanelBorder{239, 236, 230, 42};
constexpr Color kSurface{32, 36, 44, 255};
constexpr Color kSurfaceHover{46, 52, 64, 255};
constexpr Color kSurfaceActive{54, 62, 78, 255};
constexpr Color kAccent{78, 158, 255, 255};
constexpr Color kAccentSoft{78, 158, 255, 48};
constexpr Color kAccentInk{14, 22, 36, 255};
constexpr Color kInk{239, 236, 230, 255};
constexpr Color kInkMuted{148, 156, 170, 255};
constexpr Color kTrack{58, 64, 76, 255};
constexpr Color kOk{56, 201, 118, 255};
constexpr Color kWarn{232, 168, 56, 255};
constexpr Color kErr{239, 94, 94, 255};
}  // namespace palette

enum class IconKind {
    kNone,
    kMonitor,
    kAlign,
    kRecenter,
    kSliders,
    kAudioOn,
    kAudioMute,
    kHosts,
    kUsb,
    kWifi,
    kWindows,
    kMac,
};

class Canvas {
public:
    Canvas(int width, int height);

    int Width() const { return width_; }
    int Height() const { return height_; }
    const std::vector<uint8_t>& Pixels() const { return pixels_; }
    std::vector<uint8_t>& MutablePixels() { return pixels_; }

    void Clear(Color c = {0, 0, 0, 0});
    void BlendPixel(int x, int yFromTop, Color c, float coverage = 1.0f);
    void FillRect(int x, int y, int w, int h, Color c);
    void FillRoundedRect(float x, float y, float w, float h, float radius, Color c);
    void StrokeRoundedRect(float x, float y, float w, float h, float radius, float thickness, Color c);
    void FillCircle(float cx, float cy, float radius, Color c);
    void DrawLine(float x0, float y0, float x1, float y1, float thickness, Color c);

    // 英語 ASCII テキスト描画（scale は 1〜6、通常 3〜4）。幅（px）を返す
    static int MeasureTextWidth(const std::string& text, int scale);
    static int TextHeight(int scale);
    int DrawText(int x, int yTop, const std::string& text, int scale, Color c);
    void DrawTextCentered(float cx, float cy, const std::string& text, int scale, Color c);

    // 幾何学ベクターアイコン（boxSize x boxSize の中心に描く）
    void DrawIcon(IconKind kind, float cx, float cy, float size, Color c);

private:
    int width_ = 0;
    int height_ = 0;
    std::vector<uint8_t> pixels_;
};

}  // namespace vellum::ui
