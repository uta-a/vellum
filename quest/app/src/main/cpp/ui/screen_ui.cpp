#include "screen_ui.h"

#include <GLES3/gl3.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

#include "log.h"

namespace {

constexpr int kCursorSize = 32;
// カーソルの見た目の大きさ（レイの原点からの距離に対する比。約 0.7°）
constexpr float kCursorScale = 0.012f;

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
    // release 後にコンポジタが読む前に書き込みを完了させる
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

void CursorOverlay::Init(XrSession session) {
    const float center = (kCursorSize - 1) * 0.5f;
    const float outer = kCursorSize * 0.5f - 0.5f;
    const float inner = outer - 3.0f;

    if (swapchain_.Init(session, kCursorSize, kCursorSize, "cursor")) {
        // 通常時: 白い円に暗い縁。アルファは premultiplied（BLEND_TEXTURE_SOURCE_ALPHA_BIT で合成する）
        pixels_.assign(static_cast<size_t>(kCursorSize) * kCursorSize * 4, 0);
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

    if (pressedSwapchain_.Init(session, kCursorSize, kCursorSize, "cursor pressed")) {
        // 押下 / ピンチ中: 明るいアクセントブルーに白い芯と暗い縁（触覚の無い手操作の確定感用）
        pressedPixels_.assign(static_cast<size_t>(kCursorSize) * kCursorSize * 4, 0);
        const float core = inner - 4.5f;
        for (int y = 0; y < kCursorSize; ++y) {
            for (int x = 0; x < kCursorSize; ++x) {
                const float r = std::hypot(x - center, y - center);
                const float alpha = std::min(std::max(outer - r + 0.5f, 0.0f), 1.0f);
                const float fill = std::min(std::max(inner - r + 0.5f, 0.0f), 1.0f);
                const float coreMix = std::min(std::max(core - r + 0.5f, 0.0f), 1.0f);
                // アクセント色 (#38BDF8) と白芯 (#FFFFFF) を合成し premultiply する
                const float rr = (56.0f + (255.0f - 56.0f) * coreMix) * fill;
                const float gg = (189.0f + (255.0f - 189.0f) * coreMix) * fill;
                const float bb = (248.0f + (255.0f - 248.0f) * coreMix) * fill;
                uint8_t* p = &pressedPixels_[(static_cast<size_t>(y) * kCursorSize + x) * 4];
                p[0] = static_cast<uint8_t>(std::lround(rr * alpha));
                p[1] = static_cast<uint8_t>(std::lround(gg * alpha));
                p[2] = static_cast<uint8_t>(std::lround(bb * alpha));
                p[3] = static_cast<uint8_t>(std::lround(alpha * 255.0f));
            }
        }
    }
}

void CursorOverlay::Shutdown() {
    swapchain_.Shutdown();
    pressedSwapchain_.Shutdown();
    normalReady_ = false;
    pressedReady_ = false;
}

bool CursorOverlay::PrepareFrame(bool needNormal, bool needPressed) {
    normalReady_ = false;
    pressedReady_ = false;
    if (needPressed && pressedSwapchain_.Valid()) {
        pressedReady_ = pressedSwapchain_.PrepareFrame(pressedPixels_, 1);
    }
    // pressed 用スワップチェーンが使えない場合は通常側へフォールバックできるよう準備する
    if (needNormal || (needPressed && !pressedReady_)) {
        normalReady_ = swapchain_.PrepareFrame(pixels_, 1);
    }
    return normalReady_ || pressedReady_;
}

const XrCompositionLayerBaseHeader* CursorOverlay::BuildLayer(int hand, XrSpace space, const CursorInfo& cursor) {
    const bool usePressed = cursor.pressed && pressedReady_;
    if (!usePressed && !normalReady_) {
        return nullptr;
    }
    XrCompositionLayerQuad& quad = quads_[hand];
    quad = {XR_TYPE_COMPOSITION_LAYER_QUAD};
    quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    quad.space = space;
    quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    quad.subImage = usePressed ? pressedSwapchain_.SubImage() : swapchain_.SubImage();
    Posef pose;
    pose.orientation = cursor.facing;
    pose.position = cursor.position;
    quad.pose = ToXrPose(pose);
    const float scale = usePressed ? (kCursorScale * 0.84f) : kCursorScale;
    const float size = std::max(cursor.distance * scale, 0.005f);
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
