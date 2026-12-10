#include "ui_canvas.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "third_party/mini_font5x7.h"

namespace vellum::ui {
namespace {

float Clamp01(float v) { return std::clamp(v, 0.0f, 1.0f); }

// 中心 (cx, cy)、半幅 (hx, hy)、角丸 r の符号付き距離（負が内側）
float RoundedBoxSdf(float px, float py, float cx, float cy, float hx, float hy, float r) {
    const float qx = std::fabs(px - cx) - (hx - r);
    const float qy = std::fabs(py - cy) - (hy - r);
    const float ox = std::max(qx, 0.0f);
    const float oy = std::max(qy, 0.0f);
    return std::hypot(ox, oy) + std::min(std::max(qx, qy), 0.0f) - r;
}

float SegmentDist(float px, float py, float x0, float y0, float x1, float y1) {
    const float vx = x1 - x0;
    const float vy = y1 - y0;
    const float lenSq = vx * vx + vy * vy;
    float t = 0.0f;
    if (lenSq > 1e-6f) {
        t = Clamp01(((px - x0) * vx + (py - y0) * vy) / lenSq);
    }
    return std::hypot(px - (x0 + vx * t), py - (y0 + vy * t));
}

}  // namespace

Canvas::Canvas(int width, int height)
    : width_(std::max(1, width)),
      height_(std::max(1, height)),
      pixels_(static_cast<size_t>(width_) * height_ * 4, 0) {}

void Canvas::Clear(Color c) {
    if (c.r == 0 && c.g == 0 && c.b == 0 && c.a == 0) {
        std::memset(pixels_.data(), 0, pixels_.size());
        return;
    }
    const size_t count = static_cast<size_t>(width_) * height_;
    for (size_t i = 0; i < count; ++i) {
        pixels_[i * 4 + 0] = c.r;
        pixels_[i * 4 + 1] = c.g;
        pixels_[i * 4 + 2] = c.b;
        pixels_[i * 4 + 3] = c.a;
    }
}

void Canvas::BlendPixel(int x, int yFromTop, Color c, float coverage) {
    if (x < 0 || x >= width_ || yFromTop < 0 || yFromTop >= height_ || coverage <= 0.0f) {
        return;
    }
    const float srcA = (static_cast<float>(c.a) / 255.0f) * Clamp01(coverage);
    if (srcA <= 0.001f) {
        return;
    }
    const int row = height_ - 1 - yFromTop;
    uint8_t* dst = &pixels_[(static_cast<size_t>(row) * width_ + x) * 4];
    const float dstA = static_cast<float>(dst[3]) / 255.0f;
    const float outA = srcA + dstA * (1.0f - srcA);
    if (outA <= 0.001f) {
        return;
    }
    const float invOutA = 1.0f / outA;
    auto blend = [&](uint8_t s, uint8_t d) -> uint8_t {
        const float v = (static_cast<float>(s) * srcA + static_cast<float>(d) * dstA * (1.0f - srcA)) * invOutA;
        return static_cast<uint8_t>(std::clamp(std::lround(v), 0l, 255l));
    };
    dst[0] = blend(c.r, dst[0]);
    dst[1] = blend(c.g, dst[1]);
    dst[2] = blend(c.b, dst[2]);
    dst[3] = static_cast<uint8_t>(std::clamp(std::lround(outA * 255.0f), 0l, 255l));
}

void Canvas::FillRect(int x, int y, int w, int h, Color c) {
    const int x0 = std::max(0, x);
    const int y0 = std::max(0, y);
    const int x1 = std::min(width_, x + w);
    const int y1 = std::min(height_, y + h);
    for (int py = y0; py < y1; ++py) {
        for (int px = x0; px < x1; ++px) {
            BlendPixel(px, py, c, 1.0f);
        }
    }
}

void Canvas::FillRoundedRect(float x, float y, float w, float h, float radius, Color c) {
    if (w <= 0.0f || h <= 0.0f) {
        return;
    }
    const float r = std::clamp(radius, 0.0f, std::min(w, h) * 0.5f);
    const float cx = x + w * 0.5f;
    const float cy = y + h * 0.5f;
    const float hx = w * 0.5f;
    const float hy = h * 0.5f;
    const int x0 = std::max(0, static_cast<int>(std::floor(x - 1.0f)));
    const int y0 = std::max(0, static_cast<int>(std::floor(y - 1.0f)));
    const int x1 = std::min(width_, static_cast<int>(std::ceil(x + w + 1.0f)));
    const int y1 = std::min(height_, static_cast<int>(std::ceil(y + h + 1.0f)));
    for (int py = y0; py < y1; ++py) {
        for (int px = x0; px < x1; ++px) {
            const float d = RoundedBoxSdf(px + 0.5f, py + 0.5f, cx, cy, hx, hy, r);
            if (d < 0.5f) {
                BlendPixel(px, py, c, Clamp01(0.5f - d));
            }
        }
    }
}

void Canvas::StrokeRoundedRect(float x, float y, float w, float h, float radius, float thickness, Color c) {
    if (w <= 0.0f || h <= 0.0f || thickness <= 0.0f) {
        return;
    }
    const float r = std::clamp(radius, 0.0f, std::min(w, h) * 0.5f);
    const float cx = x + w * 0.5f;
    const float cy = y + h * 0.5f;
    const float hx = w * 0.5f;
    const float hy = h * 0.5f;
    const float halfT = thickness * 0.5f;
    const int x0 = std::max(0, static_cast<int>(std::floor(x - halfT - 1.0f)));
    const int y0 = std::max(0, static_cast<int>(std::floor(y - halfT - 1.0f)));
    const int x1 = std::min(width_, static_cast<int>(std::ceil(x + w + halfT + 1.0f)));
    const int y1 = std::min(height_, static_cast<int>(std::ceil(y + h + halfT + 1.0f)));
    for (int py = y0; py < y1; ++py) {
        for (int px = x0; px < x1; ++px) {
            const float d = std::fabs(RoundedBoxSdf(px + 0.5f, py + 0.5f, cx, cy, hx, hy, r)) - halfT;
            if (d < 0.5f) {
                BlendPixel(px, py, c, Clamp01(0.5f - d));
            }
        }
    }
}

void Canvas::FillCircle(float cx, float cy, float radius, Color c) {
    if (radius <= 0.0f) {
        return;
    }
    const int x0 = std::max(0, static_cast<int>(std::floor(cx - radius - 1.0f)));
    const int y0 = std::max(0, static_cast<int>(std::floor(cy - radius - 1.0f)));
    const int x1 = std::min(width_, static_cast<int>(std::ceil(cx + radius + 1.0f)));
    const int y1 = std::min(height_, static_cast<int>(std::ceil(cy + radius + 1.0f)));
    for (int py = y0; py < y1; ++py) {
        for (int px = x0; px < x1; ++px) {
            const float d = std::hypot(px + 0.5f - cx, py + 0.5f - cy) - radius;
            if (d < 0.5f) {
                BlendPixel(px, py, c, Clamp01(0.5f - d));
            }
        }
    }
}

void Canvas::DrawLine(float x0, float y0, float x1, float y1, float thickness, Color c) {
    const float halfT = thickness * 0.5f;
    const int bx0 = std::max(0, static_cast<int>(std::floor(std::min(x0, x1) - halfT - 1.0f)));
    const int by0 = std::max(0, static_cast<int>(std::floor(std::min(y0, y1) - halfT - 1.0f)));
    const int bx1 = std::min(width_, static_cast<int>(std::ceil(std::max(x0, x1) + halfT + 1.0f)));
    const int by1 = std::min(height_, static_cast<int>(std::ceil(std::max(y0, y1) + halfT + 1.0f)));
    for (int py = by0; py < by1; ++py) {
        for (int px = bx0; px < bx1; ++px) {
            const float d = SegmentDist(px + 0.5f, py + 0.5f, x0, y0, x1, y1) - halfT;
            if (d < 0.5f) {
                BlendPixel(px, py, c, Clamp01(0.5f - d));
            }
        }
    }
}

int Canvas::MeasureTextWidth(const std::string& text, int scale) {
    if (text.empty() || scale <= 0) {
        return 0;
    }
    const int cell = (mini_font::kGlyphWidth + 1) * scale;
    return static_cast<int>(text.size()) * cell - scale;
}

int Canvas::TextHeight(int scale) { return mini_font::kGlyphHeight * std::max(1, scale); }

int Canvas::DrawText(int x, int yTop, const std::string& text, int scale, Color c) {
    if (scale <= 0 || text.empty()) {
        return 0;
    }
    const int cell = (mini_font::kGlyphWidth + 1) * scale;
    int penX = x;
    for (char ch : text) {
        if (penX >= width_) {
            break;
        }
        const uint8_t* glyph = mini_font::GetGlyph(ch);
        for (int row = 0; row < mini_font::kGlyphHeight; ++row) {
            for (int col = 0; col < mini_font::kGlyphWidth; ++col) {
                if ((glyph[row] & (1u << (mini_font::kGlyphWidth - 1 - col))) == 0) {
                    continue;
                }
                FillRect(penX + col * scale, yTop + row * scale, scale, scale, c);
            }
        }
        penX += cell;
    }
    return penX - x;
}

void Canvas::DrawTextCentered(float cx, float cy, const std::string& text, int scale, Color c) {
    const int w = MeasureTextWidth(text, scale);
    const int h = TextHeight(scale);
    DrawText(static_cast<int>(std::lround(cx - w * 0.5f)),
             static_cast<int>(std::lround(cy - h * 0.5f)), text, scale, c);
}

void Canvas::DrawIcon(IconKind kind, float cx, float cy, float size, Color c) {
    const float h = size * 0.5f;
    const float t = std::max(2.0f, size * 0.11f);
    switch (kind) {
        case IconKind::kNone:
            break;
        case IconKind::kMonitor:
            StrokeRoundedRect(cx - h, cy - h * 0.8f, size, size * 0.68f, size * 0.14f, t, c);
            DrawLine(cx, cy + h * 0.58f, cx, cy + h * 0.88f, t, c);
            DrawLine(cx - h * 0.45f, cy + h * 0.9f, cx + h * 0.45f, cy + h * 0.9f, t, c);
            break;
        case IconKind::kAlign:
            // 3 枚の弧状配置を表すミニディスプレイ
            StrokeRoundedRect(cx - h * 0.95f, cy - h * 0.35f, size * 0.28f, size * 0.42f, 2.0f, t, c);
            StrokeRoundedRect(cx - h * 0.28f, cy - h * 0.52f, size * 0.28f, size * 0.52f, 2.0f, t, c);
            StrokeRoundedRect(cx + h * 0.38f, cy - h * 0.35f, size * 0.28f, size * 0.42f, 2.0f, t, c);
            break;
        case IconKind::kRecenter:
            // ターゲットクロスヘア
            StrokeRoundedRect(cx - h * 0.65f, cy - h * 0.65f, size * 0.65f, size * 0.65f, size * 0.325f, t, c);
            DrawLine(cx - h, cy, cx - h * 0.4f, cy, t, c);
            DrawLine(cx + h * 0.4f, cy, cx + h, cy, t, c);
            DrawLine(cx, cy - h, cx, cy - h * 0.4f, t, c);
            DrawLine(cx, cy + h * 0.4f, cx, cy + h, t, c);
            break;
        case IconKind::kSliders:
            DrawLine(cx - h, cy - h * 0.5f, cx + h, cy - h * 0.5f, t, c);
            FillCircle(cx - h * 0.25f, cy - h * 0.5f, t * 1.15f, c);
            DrawLine(cx - h, cy, cx + h, cy, t, c);
            FillCircle(cx + h * 0.35f, cy, t * 1.15f, c);
            DrawLine(cx - h, cy + h * 0.5f, cx + h, cy + h * 0.5f, t, c);
            FillCircle(cx - h * 0.1f, cy + h * 0.5f, t * 1.15f, c);
            break;
        case IconKind::kAudioOn:
        case IconKind::kAudioMute:
            FillRoundedRect(cx - h * 0.85f, cy - h * 0.32f, size * 0.28f, size * 0.32f, 2.0f, c);
            DrawLine(cx - h * 0.3f, cy - h * 0.3f, cx + h * 0.12f, cy - h * 0.7f, t, c);
            DrawLine(cx + h * 0.12f, cy - h * 0.7f, cx + h * 0.12f, cy + h * 0.7f, t, c);
            DrawLine(cx + h * 0.12f, cy + h * 0.7f, cx - h * 0.3f, cy + h * 0.3f, t, c);
            if (kind == IconKind::kAudioOn) {
                DrawLine(cx + h * 0.45f, cy - h * 0.35f, cx + h * 0.55f, cy + h * 0.35f, t, c);
                DrawLine(cx + h * 0.8f, cy - h * 0.6f, cx + h * 0.9f, cy + h * 0.6f, t, c);
            } else {
                DrawLine(cx + h * 0.42f, cy - h * 0.38f, cx + h * 0.95f, cy + h * 0.38f, t, palette::kErr);
                DrawLine(cx + h * 0.95f, cy - h * 0.38f, cx + h * 0.42f, cy + h * 0.38f, t, palette::kErr);
            }
            break;
        case IconKind::kHosts:
            StrokeRoundedRect(cx - h * 0.85f, cy - h * 0.75f, size * 0.85f, size * 0.35f, 3.0f, t, c);
            StrokeRoundedRect(cx - h * 0.85f, cy + h * 0.1f, size * 0.85f, size * 0.35f, 3.0f, t, c);
            FillCircle(cx + h * 0.55f, cy - h * 0.4f, t * 0.7f, c);
            FillCircle(cx + h * 0.55f, cy + h * 0.45f, t * 0.7f, c);
            break;
        case IconKind::kUsb:
            DrawLine(cx - h * 0.8f, cy, cx + h * 0.8f, cy, t, c);
            FillCircle(cx - h * 0.75f, cy, t * 1.1f, c);
            DrawLine(cx - h * 0.15f, cy, cx + h * 0.25f, cy - h * 0.5f, t, c);
            FillCircle(cx + h * 0.35f, cy - h * 0.5f, t * 0.85f, c);
            DrawLine(cx + h * 0.05f, cy, cx + h * 0.4f, cy + h * 0.5f, t, c);
            FillRoundedRect(cx + h * 0.35f, cy + h * 0.35f, t * 1.7f, t * 1.7f, 1.0f, c);
            break;
        case IconKind::kWifi:
            FillCircle(cx, cy + h * 0.65f, t * 0.95f, c);
            DrawLine(cx - h * 0.35f, cy + h * 0.25f, cx, cy + h * 0.05f, t, c);
            DrawLine(cx, cy + h * 0.05f, cx + h * 0.35f, cy + h * 0.25f, t, c);
            DrawLine(cx - h * 0.75f, cy - h * 0.15f, cx, cy - h * 0.45f, t, c);
            DrawLine(cx, cy - h * 0.45f, cx + h * 0.75f, cy - h * 0.15f, t, c);
            break;
        case IconKind::kWindows: {
            const float g = size * 0.07f;
            const float bw = h - g;
            FillRoundedRect(cx - h, cy - h, bw, bw, 2.0f, c);
            FillRoundedRect(cx + g, cy - h, bw, bw, 2.0f, c);
            FillRoundedRect(cx - h, cy + g, bw, bw, 2.0f, c);
            FillRoundedRect(cx + g, cy + g, bw, bw, 2.0f, c);
            break;
        }
        case IconKind::kMac:
            StrokeRoundedRect(cx - h * 0.85f, cy - h * 0.7f, size * 0.85f, size * 0.6f, size * 0.12f, t, c);
            DrawLine(cx - h, cy + h * 0.65f, cx + h, cy + h * 0.65f, t * 1.2f, c);
            break;
    }
}

}  // namespace vellum::ui
