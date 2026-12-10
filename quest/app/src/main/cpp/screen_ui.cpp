#include "screen_ui.h"

#include <GLES3/gl3.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

#include "log.h"
#include "third_party/mini_font5x7.h"

namespace {

constexpr int kFontScale = 4;
constexpr int kGlyphCellWidth = (mini_font::kGlyphWidth + 1) * kFontScale;
constexpr int kRowHeight = kBarPixelHeight / kBarRows;
constexpr int kLabelX = 12;
constexpr int kTrackThickness = 6;
constexpr int kKnobWidth = 12;
constexpr int kKnobHeight = 36;
constexpr int kSwitchWidth = 96;

constexpr int kCursorSize = 32;
// カーソルの見た目の大きさ（レイの原点からの距離に対する比。約 0.7°）
constexpr float kCursorScale = 0.012f;

// buffer の行は GL のテクスチャ行順（下から上）。yFromTop で上からの行を受け、書き込み時に上下を入れ替える
void SetPixel(std::vector<uint8_t>* pixels, int width, int height, int x, int yFromTop, uint8_t r, uint8_t g,
              uint8_t b, uint8_t a) {
    if (x < 0 || x >= width || yFromTop < 0 || yFromTop >= height) {
        return;
    }
    const int row = height - 1 - yFromTop;
    uint8_t* p = &(*pixels)[(static_cast<size_t>(row) * width + x) * 4];
    p[0] = r;
    p[1] = g;
    p[2] = b;
    p[3] = a;
}

void FillRect(std::vector<uint8_t>* pixels, int x0, int y0, int x1, int y1, uint8_t r, uint8_t g, uint8_t b) {
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            SetPixel(pixels, kBarPixelWidth, kBarPixelHeight, x, y, r, g, b, 255);
        }
    }
}

void DrawText(std::vector<uint8_t>* pixels, int x, int yTop, const char* text, uint8_t r, uint8_t g, uint8_t b) {
    int penX = x;
    for (const char* c = text; *c != '\0'; ++c) {
        if (penX + kGlyphCellWidth > kBarPixelWidth) {
            break;
        }
        const uint8_t* glyph = mini_font::GetGlyph(*c);
        for (int row = 0; row < mini_font::kGlyphHeight; ++row) {
            for (int col = 0; col < mini_font::kGlyphWidth; ++col) {
                if ((glyph[row] & (1u << (mini_font::kGlyphWidth - 1 - col))) == 0) {
                    continue;
                }
                FillRect(pixels, penX + col * kFontScale, yTop + row * kFontScale, penX + (col + 1) * kFontScale,
                         yTop + (row + 1) * kFontScale, r, g, b);
            }
        }
        penX += kGlyphCellWidth;
    }
}

int KnobX(float fraction) {
    return kBarTrackX0 + static_cast<int>(std::lround(fraction * static_cast<float>(kBarTrackX1 - kBarTrackX0)));
}

}  // namespace

bool OverlaySwapchain::Init(XrSession session, int width, int height, const char* name) {
    name_ = name;
    width_ = width;
    height_ = height;

    XrSwapchainCreateInfo createInfo{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    createInfo.usageFlags = XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT |
                            XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    createInfo.format = GL_RGBA8;
    createInfo.sampleCount = 1;
    createInfo.width = width;
    createInfo.height = height;
    createInfo.faceCount = 1;
    createInfo.arraySize = 1;
    createInfo.mipCount = 1;
    if (XR_FAILED(xrCreateSwapchain(session, &createInfo, &swapchain_))) {
        LOGW("%s: xrCreateSwapchain %dx%d failed; disabled", name_, width, height);
        swapchain_ = XR_NULL_HANDLE;
        return false;
    }
    uint32_t count = 0;
    if (XR_FAILED(xrEnumerateSwapchainImages(swapchain_, 0, &count, nullptr))) {
        LOGW("%s: xrEnumerateSwapchainImages failed; disabled", name_);
        Destroy();
        return false;
    }
    images_.assign(count, XrSwapchainImageOpenGLESKHR{XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
    if (XR_FAILED(xrEnumerateSwapchainImages(swapchain_, count, &count,
                                             reinterpret_cast<XrSwapchainImageBaseHeader*>(images_.data())))) {
        LOGW("%s: xrEnumerateSwapchainImages failed; disabled", name_);
        Destroy();
        return false;
    }
    imageGeneration_.assign(count, 0);
    LOGI("%s: swapchain created %dx%d images=%u", name_, width, height, count);
    return true;
}

void OverlaySwapchain::Destroy() {
    if (swapchain_ != XR_NULL_HANDLE) {
        xrDestroySwapchain(swapchain_);
        swapchain_ = XR_NULL_HANDLE;
    }
    images_.clear();
    imageGeneration_.clear();
}

void OverlaySwapchain::Shutdown() {
    Destroy();
}

bool OverlaySwapchain::PrepareFrame(const std::vector<uint8_t>& pixels, uint64_t generation) {
    if (!Valid() || pixels.size() != static_cast<size_t>(width_) * height_ * 4) {
        return false;
    }
    XrSwapchainImageAcquireInfo acquireInfo{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    uint32_t index = 0;
    if (XR_FAILED(xrAcquireSwapchainImage(swapchain_, &acquireInfo, &index))) {
        LOGE("%s: xrAcquireSwapchainImage failed", name_);
        return false;
    }
    XrSwapchainImageWaitInfo waitInfo{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    waitInfo.timeout = XR_INFINITE_DURATION;
    if (XR_FAILED(xrWaitSwapchainImage(swapchain_, &waitInfo))) {
        LOGE("%s: xrWaitSwapchainImage failed; disabled", name_);
        Destroy();
        return false;
    }

    if (imageGeneration_[index] != generation) {
        while (glGetError() != GL_NO_ERROR) {
        }
        glBindTexture(GL_TEXTURE_2D, images_[index].image);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width_, height_, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        glBindTexture(GL_TEXTURE_2D, 0);
        // release 後にコンポジタが読む前に書き込みを完了させる（hud_overlay.cpp と同じ）
        glFinish();
        const GLenum error = glGetError();
        if (error != GL_NO_ERROR) {
            LOGE("%s: glTexSubImage2D failed: 0x%x", name_, error);
        } else {
            imageGeneration_[index] = generation;
        }
    }

    XrSwapchainImageReleaseInfo releaseInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    if (XR_FAILED(xrReleaseSwapchainImage(swapchain_, &releaseInfo))) {
        LOGE("%s: xrReleaseSwapchainImage failed", name_);
        return false;
    }
    return imageGeneration_[index] == generation;
}

XrSwapchainSubImage OverlaySwapchain::SubImage() const {
    XrSwapchainSubImage subImage{};
    subImage.swapchain = swapchain_;
    subImage.imageRect.offset = {0, 0};
    subImage.imageRect.extent = {width_, height_};
    subImage.imageArrayIndex = 0;
    return subImage;
}

bool ControlBarOverlay::Content::operator==(const Content& other) const {
    return curve100 == other.curve100 && angle == other.angle && distance10 == other.distance10 &&
           sharpen == other.sharpen && knob[0] == other.knob[0] && knob[1] == other.knob[1] &&
           knob[2] == other.knob[2] && active == other.active && hovered == other.hovered;
}

void ControlBarOverlay::Init(XrSession session) {
    swapchain_.Init(session, kBarPixelWidth, kBarPixelHeight, "control bar");
}

void ControlBarOverlay::Shutdown() {
    swapchain_.Shutdown();
}

void ControlBarOverlay::SetContent(const ScreenLayout& layout, BarControl active, BarControl hovered) {
    Content content;
    content.curve100 = static_cast<int>(std::lround(layout.curve * 100.0f));
    content.angle = static_cast<int>(std::lround(layout.angleDeg));
    content.distance10 = static_cast<int>(std::lround(layout.distance * 10.0f));
    content.sharpen = layout.sharpen ? 1 : 0;
    content.knob[0] = KnobX(SliderFraction(BarControl::kCurve, layout));
    content.knob[1] = KnobX(SliderFraction(BarControl::kSize, layout));
    content.knob[2] = KnobX(SliderFraction(BarControl::kDistance, layout));
    content.active = static_cast<int>(active);
    content.hovered = static_cast<int>(hovered);
    if (generation_ != 0 && content == content_) {
        return;
    }
    content_ = content;
    Render();
    ++generation_;
}

void ControlBarOverlay::Render() {
    pixels_.assign(static_cast<size_t>(kBarPixelWidth) * kBarPixelHeight * 4, 0);
    FillRect(&pixels_, 0, 0, kBarPixelWidth, kBarPixelHeight, 32, 32, 40);

    static const char* const kLabels[kBarRows] = {"CURVE", "SIZE", "DIST", "SHARPEN"};
    char values[kBarRows][16];
    std::snprintf(values[0], sizeof(values[0]), "%d.%02d", content_.curve100 / 100, content_.curve100 % 100);
    std::snprintf(values[1], sizeof(values[1]), "%dDEG", content_.angle);
    std::snprintf(values[2], sizeof(values[2]), "%d.%dM", content_.distance10 / 10, content_.distance10 % 10);
    std::snprintf(values[3], sizeof(values[3]), "%s", content_.sharpen ? "ON" : "OFF");

    const int textTop = (kRowHeight - mini_font::kGlyphHeight * kFontScale) / 2;
    for (int row = 0; row < kBarRows; ++row) {
        const int y0 = row * kRowHeight;
        const int mid = y0 + kRowHeight / 2;
        const bool active = content_.active == row;
        if (active || content_.hovered == row) {
            FillRect(&pixels_, 0, y0, kBarPixelWidth, y0 + kRowHeight, 56, 56, 76);
        }
        if (row > 0) {
            FillRect(&pixels_, 0, y0, kBarPixelWidth, y0 + 1, 64, 64, 72);
        }
        DrawText(&pixels_, kLabelX, y0 + textTop, kLabels[row], 230, 230, 230);
        DrawText(&pixels_, kBarValueX, y0 + textTop, values[row], 230, 230, 230);

        if (row == static_cast<int>(BarControl::kSharpen)) {
            const bool on = content_.sharpen != 0;
            const int top = mid - kKnobHeight / 2;
            FillRect(&pixels_, kBarTrackX0, top, kBarTrackX0 + kSwitchWidth, top + kKnobHeight,
                     on ? 60 : 90, on ? 180 : 90, on ? 110 : 100);
            const int knobX = on ? kBarTrackX0 + kSwitchWidth - kKnobHeight : kBarTrackX0;
            FillRect(&pixels_, knobX + 3, top + 3, knobX + kKnobHeight - 3, top + kKnobHeight - 3, 240, 240, 240);
            continue;
        }
        const int knob = content_.knob[row];
        FillRect(&pixels_, kBarTrackX0, mid - kTrackThickness / 2, kBarTrackX1, mid + kTrackThickness / 2, 100, 100,
                 112);
        FillRect(&pixels_, kBarTrackX0, mid - kTrackThickness / 2, knob, mid + kTrackThickness / 2, 80, 160, 255);
        FillRect(&pixels_, knob - kKnobWidth / 2, mid - kKnobHeight / 2, knob + kKnobWidth / 2,
                 mid + kKnobHeight / 2, 255, active ? 220 : 255, active ? 80 : 255);
    }
}

bool ControlBarOverlay::PrepareFrame() {
    return generation_ != 0 && swapchain_.PrepareFrame(pixels_, generation_);
}

const XrCompositionLayerBaseHeader* ControlBarOverlay::BuildLayer(XrSpace space, const BarGeometry& bar) {
    quad_ = {XR_TYPE_COMPOSITION_LAYER_QUAD};
    quad_.layerFlags = 0;
    quad_.space = space;
    quad_.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    quad_.subImage = swapchain_.SubImage();
    quad_.pose = ToXrPose(bar.pose);
    quad_.size = {bar.width, bar.height};
    return reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad_);
}

void CursorOverlay::Init(XrSession session) {
    if (!swapchain_.Init(session, kCursorSize, kCursorSize, "cursor")) {
        return;
    }
    // 白い円に暗い縁。アルファは premultiplied（BLEND_TEXTURE_SOURCE_ALPHA_BIT で合成する）
    pixels_.assign(static_cast<size_t>(kCursorSize) * kCursorSize * 4, 0);
    const float center = (kCursorSize - 1) * 0.5f;
    const float outer = kCursorSize * 0.5f - 0.5f;
    const float inner = outer - 3.0f;
    for (int y = 0; y < kCursorSize; ++y) {
        for (int x = 0; x < kCursorSize; ++x) {
            const float r = std::hypot(x - center, y - center);
            const float alpha = std::min(std::max(outer - r + 0.5f, 0.0f), 1.0f);
            const float white = std::min(std::max(inner - r + 0.5f, 0.0f), 1.0f);
            const uint8_t a = static_cast<uint8_t>(std::lround(alpha * 255.0f));
            const uint8_t c = static_cast<uint8_t>(std::lround(std::min(white, alpha) * 255.0f));
            uint8_t* p = &pixels_[(static_cast<size_t>(y) * kCursorSize + x) * 4];
            p[0] = c;
            p[1] = c;
            p[2] = c;
            p[3] = a;
        }
    }
}

void CursorOverlay::Shutdown() {
    swapchain_.Shutdown();
}

bool CursorOverlay::PrepareFrame() {
    return swapchain_.PrepareFrame(pixels_, 1);
}

const XrCompositionLayerBaseHeader* CursorOverlay::BuildLayer(int hand, XrSpace space, const CursorInfo& cursor) {
    XrCompositionLayerQuad& quad = quads_[hand];
    quad = {XR_TYPE_COMPOSITION_LAYER_QUAD};
    quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    quad.space = space;
    quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    quad.subImage = swapchain_.SubImage();
    Posef pose;
    pose.orientation = cursor.facing;
    pose.position = cursor.position;
    quad.pose = ToXrPose(pose);
    const float size = std::max(cursor.distance * kCursorScale, 0.005f);
    quad.size = {size, size};
    return reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad);
}

namespace {

void PremultiplyAlpha(std::vector<uint8_t>* pixels) {
    for (size_t i = 0; i + 3 < pixels->size(); i += 4) {
        const uint32_t a = (*pixels)[i + 3];
        if (a == 255) continue;
        if (a == 0) {
            (*pixels)[i] = (*pixels)[i + 1] = (*pixels)[i + 2] = 0;
            continue;
        }
        (*pixels)[i + 0] = static_cast<uint8_t>((static_cast<uint32_t>((*pixels)[i + 0]) * a + 127) / 255);
        (*pixels)[i + 1] = static_cast<uint8_t>((static_cast<uint32_t>((*pixels)[i + 1]) * a + 127) / 255);
        (*pixels)[i + 2] = static_cast<uint8_t>((static_cast<uint32_t>((*pixels)[i + 2]) * a + 127) / 255);
    }
}

uint64_t HashMix(uint64_t h, uint64_t v) {
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h;
}

uint64_t HashString(uint64_t h, const std::string& s) {
    for (unsigned char c : s) {
        h = HashMix(h, c);
    }
    return HashMix(h, s.size());
}

}  // namespace

void SpatialDockOverlay::Init(XrSession session) {
    compactSwapchain_.Init(session, vellum::ui::kDockWidth, vellum::ui::kDockCompactHeight, "spatial dock compact");
    expandedSwapchain_.Init(session, vellum::ui::kDockWidth, vellum::ui::kDockExpandedHeight, "spatial dock expanded");
}

void SpatialDockOverlay::Shutdown() {
    compactSwapchain_.Shutdown();
    expandedSwapchain_.Shutdown();
}

void SpatialDockOverlay::SetModel(const vellum::ui::DockModel& model) {
    uint64_t h = 0x517cc1b727220a95ull;
    h = HashMix(h, static_cast<uint64_t>(model.screenCount));
    h = HashMix(h, static_cast<uint64_t>(model.activeScreenIndex));
    h = HashMix(h, model.adjustExpanded ? 1u : 0u);
    h = HashMix(h, model.hostsOpen ? 1u : 0u);
    h = HashMix(h, model.audioMuted ? 1u : 0u);
    h = HashMix(h, model.connected ? 1u : 0u);
    h = HashMix(h, model.videoActive ? 1u : 0u);
    h = HashMix(h, model.hasError ? 1u : 0u);
    h = HashString(h, model.statusBadge);
    h = HashMix(h, static_cast<uint64_t>(std::lround(model.activeLayout.curve * 100.0f)));
    h = HashMix(h, static_cast<uint64_t>(std::lround(model.activeLayout.angleDeg)));
    h = HashMix(h, static_cast<uint64_t>(std::lround(model.activeLayout.distance * 10.0f)));
    h = HashMix(h, static_cast<uint64_t>(std::lround(SliderFraction(BarControl::kCurve, model.activeLayout) * 530.0f)));
    h = HashMix(h, static_cast<uint64_t>(std::lround(SliderFraction(BarControl::kSize, model.activeLayout) * 530.0f)));
    h = HashMix(h, static_cast<uint64_t>(std::lround(SliderFraction(BarControl::kDistance, model.activeLayout) * 530.0f)));
    h = HashMix(h, model.activeLayout.sharpen ? 1u : 0u);
    h = HashMix(h, static_cast<uint64_t>(static_cast<int>(model.hovered) + 16));
    h = HashMix(h, static_cast<uint64_t>(static_cast<int>(model.active) + 16));
    if (generation_ != 0 && h == lastHash_) {
        return;
    }
    lastHash_ = h;
    expanded_ = model.adjustExpanded;
    vellum::ui::Canvas& canvas = expanded_ ? expandedCanvas_ : compactCanvas_;
    vellum::ui::RenderDock(model, &canvas);
    PremultiplyAlpha(&canvas.MutablePixels());
    ++generation_;
}

bool SpatialDockOverlay::PrepareFrame() {
    if (generation_ == 0) {
        return false;
    }
    return expanded_ ? expandedSwapchain_.PrepareFrame(expandedCanvas_.Pixels(), generation_)
                     : compactSwapchain_.PrepareFrame(compactCanvas_.Pixels(), generation_);
}

const XrCompositionLayerBaseHeader* SpatialDockOverlay::BuildLayer(XrSpace space, const BarGeometry& geom) {
    quad_ = {XR_TYPE_COMPOSITION_LAYER_QUAD};
    quad_.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    quad_.space = space;
    quad_.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    quad_.subImage = expanded_ ? expandedSwapchain_.SubImage() : compactSwapchain_.SubImage();
    quad_.pose = ToXrPose(geom.pose);
    quad_.size = {geom.width, geom.height};
    return reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad_);
}

void HostPickerOverlay::Init(XrSession session) {
    swapchain_.Init(session, vellum::ui::kHostCardWidth, vellum::ui::kHostCardHeight, "host picker");
}

void HostPickerOverlay::Shutdown() { swapchain_.Shutdown(); }

void HostPickerOverlay::SetModel(const vellum::ui::HostPickerModel& model) {
    uint64_t h = 0x9e3779b97f4a7c15ull;
    h = HashMix(h, model.searchingLan ? 1u : 0u);
    h = HashMix(h, model.hasError ? 1u : 0u);
    h = HashMix(h, static_cast<uint64_t>(model.hoveredRow + 16));
    h = HashString(h, model.statusLine);
    h = HashMix(h, model.hosts.size());
    for (const vellum::ui::HostItem& item : model.hosts) {
        h = HashString(h, item.label);
        h = HashString(h, item.address);
        h = HashMix(h, static_cast<uint64_t>(item.port));
        h = HashMix(h, item.osKind);
        h = HashMix(h, (item.isUsb ? 1u : 0u) | (item.isConnected ? 2u : 0u));
    }
    if (generation_ != 0 && h == lastHash_) {
        return;
    }
    lastHash_ = h;
    vellum::ui::RenderHostPicker(model, &canvas_);
    PremultiplyAlpha(&canvas_.MutablePixels());
    ++generation_;
}

bool HostPickerOverlay::PrepareFrame() {
    return generation_ != 0 && swapchain_.PrepareFrame(canvas_.Pixels(), generation_);
}

const XrCompositionLayerBaseHeader* HostPickerOverlay::BuildLayer(XrSpace space, const BarGeometry& geom) {
    quad_ = {XR_TYPE_COMPOSITION_LAYER_QUAD};
    quad_.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    quad_.space = space;
    quad_.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    quad_.subImage = swapchain_.SubImage();
    quad_.pose = ToXrPose(geom.pose);
    quad_.size = {geom.width, geom.height};
    return reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad_);
}
