#include "hud_overlay.h"

#include <GLES3/gl3.h>

#include <cmath>

#include "layer_viewer.h"
#include "log.h"
#include "third_party/mini_font5x7.h"

namespace {

// フォント 1 ピクセルあたりの表示倍率。5x7 のグリフを縦横 2 倍にして視認性を確保する
constexpr int kFontScale = 3;
constexpr int kGlyphCellWidth = (mini_font::kGlyphWidth + 1) * kFontScale;  // 文字間 1 ドット分の余白を含む
constexpr int kTextMarginX = 8;
// HudOverlay::kHeight と同じ値（private なのでここでは定数を直接書く）
constexpr int kTextMarginY = (64 - mini_font::kGlyphHeight * kFontScale) / 2;

// レイヤーの横幅（視野角）。距離（radius）によらず同じ大きさに見えるようにする。
// 縦横比は 512x64 のスワップチェーンと同じ 8:1
constexpr float kWidthRad = 20.0f * 3.14159265f / 180.0f;
constexpr float kAspect = 512.0f / 64.0f;
// メインの画面の下端との隙間（視野角）
constexpr float kGapRad = 1.0f * 3.14159265f / 180.0f;

const char* FormatName(int64_t format) {
    return format == GL_RGBA8 ? "GL_RGBA8" : "other";
}

}  // namespace

void HudOverlay::Init(XrSession session) {
    session_ = session;

    XrSwapchainCreateInfo createInfo{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    createInfo.usageFlags = XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT |
                            XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    createInfo.format = GL_RGBA8;
    createInfo.sampleCount = 1;
    createInfo.width = kWidth;
    createInfo.height = kHeight;
    createInfo.faceCount = 1;
    createInfo.arraySize = 1;
    createInfo.mipCount = 1;
    if (XR_FAILED(xrCreateSwapchain(session_, &createInfo, &swapchain_))) {
        LOGW("hud: xrCreateSwapchain %dx%d %s failed; the status overlay is disabled", kWidth, kHeight,
             FormatName(GL_RGBA8));
        swapchain_ = XR_NULL_HANDLE;
        return;
    }

    uint32_t count = 0;
    if (XR_FAILED(xrEnumerateSwapchainImages(swapchain_, 0, &count, nullptr))) {
        LOGW("hud: xrEnumerateSwapchainImages failed; the status overlay is disabled");
        DestroySwapchain();
        return;
    }
    images_.assign(count, XrSwapchainImageOpenGLESKHR{XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
    if (XR_FAILED(xrEnumerateSwapchainImages(
            swapchain_, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(images_.data())))) {
        LOGW("hud: xrEnumerateSwapchainImages failed; the status overlay is disabled");
        DestroySwapchain();
        return;
    }
    imageGeneration_.assign(count, 0);
    // 最初のフレームから何か出せるように、既定の HudState（静止画モード扱い）で 1 度描いておく
    RenderPixels();
    contentGeneration_ = 1;
    LOGI("hud overlay: swapchain created %dx%d %s images=%u", kWidth, kHeight, FormatName(GL_RGBA8), count);
}

void HudOverlay::DestroySwapchain() {
    if (swapchain_ != XR_NULL_HANDLE) {
        xrDestroySwapchain(swapchain_);
        swapchain_ = XR_NULL_HANDLE;
    }
    images_.clear();
    imageGeneration_.clear();
}

void HudOverlay::Shutdown() {
    DestroySwapchain();
}

void HudOverlay::SetState(const HudState& state) {
    if (state.kind == state_.kind && state.text == state_.text && state.colorR == state_.colorR &&
        state.colorG == state_.colorG && state.colorB == state_.colorB && state.visible == state_.visible) {
        return;
    }
    const bool contentChanged = state.text != state_.text || state.colorR != state_.colorR ||
                                state.colorG != state_.colorG || state.colorB != state_.colorB;
    state_ = state;
    if (contentChanged) {
        RenderPixels();
        ++contentGeneration_;
    }
}

// buffer の行は GL のテクスチャ行順（下から上）。yFromTop はラスタライズ時に自然な「上からの行」で
// 渡ってくるので、書き込み時に上下を入れ替える（layer_viewer.cpp の FlipRows と同じ理由）
namespace {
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
}  // namespace

void HudOverlay::RenderPixels() {
    pixels_.assign(static_cast<size_t>(kWidth) * kHeight * 4, 0);

    // 背景の帯
    for (int y = 0; y < kHeight; ++y) {
        for (int x = 0; x < kWidth; ++x) {
            SetPixel(&pixels_, kWidth, kHeight, x, y, state_.colorR, state_.colorG, state_.colorB, 255);
        }
    }

    // 背景の輝度に応じて、読みやすい方のテキスト色（黒 or 白）を選ぶ
    const int luminance = (static_cast<int>(state_.colorR) * 299 + static_cast<int>(state_.colorG) * 587 +
                          static_cast<int>(state_.colorB) * 114) /
                         1000;
    const uint8_t textColor = luminance > 140 ? 0 : 255;

    int penX = kTextMarginX;
    for (const char c : state_.text) {
        if (penX + kGlyphCellWidth > kWidth) {
            break;  // 収まらない分は切り詰める（swapchain の外へ書かない）
        }
        const uint8_t* glyph = mini_font::GetGlyph(c);
        for (int row = 0; row < mini_font::kGlyphHeight; ++row) {
            const uint8_t bits = glyph[row];
            for (int col = 0; col < mini_font::kGlyphWidth; ++col) {
                if ((bits & (1u << (mini_font::kGlyphWidth - 1 - col))) == 0) {
                    continue;
                }
                for (int sy = 0; sy < kFontScale; ++sy) {
                    for (int sx = 0; sx < kFontScale; ++sx) {
                        SetPixel(&pixels_, kWidth, kHeight, penX + col * kFontScale + sx,
                                kTextMarginY + row * kFontScale + sy, textColor, textColor, textColor, 255);
                    }
                }
            }
        }
        penX += kGlyphCellWidth;
    }
}

bool HudOverlay::PrepareFrame() {
    if (!Visible()) {
        return false;
    }

    XrSwapchainImageAcquireInfo acquireInfo{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    uint32_t index = 0;
    if (XR_FAILED(xrAcquireSwapchainImage(swapchain_, &acquireInfo, &index))) {
        LOGE("hud: xrAcquireSwapchainImage failed");
        return false;
    }
    XrSwapchainImageWaitInfo waitInfo{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    waitInfo.timeout = XR_INFINITE_DURATION;
    if (XR_FAILED(xrWaitSwapchainImage(swapchain_, &waitInfo))) {
        LOGE("hud: xrWaitSwapchainImage failed; recreating the swapchain");
        DestroySwapchain();
        return false;
    }

    if (imageGeneration_[index] != contentGeneration_) {
        while (glGetError() != GL_NO_ERROR) {
        }
        glBindTexture(GL_TEXTURE_2D, images_[index].image);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, kWidth, kHeight, GL_RGBA, GL_UNSIGNED_BYTE, pixels_.data());
        glBindTexture(GL_TEXTURE_2D, 0);
        // release 後にコンポジタが読む前に書き込みを完了させる（layer_viewer.cpp の静止画パスと同じ）
        glFinish();
        const GLenum error = glGetError();
        if (error != GL_NO_ERROR) {
            LOGE("hud: glTexSubImage2D failed: 0x%x", error);
        } else {
            imageGeneration_[index] = contentGeneration_;
        }
    }

    XrSwapchainImageReleaseInfo releaseInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    if (XR_FAILED(xrReleaseSwapchainImage(swapchain_, &releaseInfo))) {
        LOGE("hud: xrReleaseSwapchainImage failed");
        return false;
    }
    return imageGeneration_[index] == contentGeneration_;
}

const XrCompositionLayerBaseHeader* HudOverlay::BuildLayer(XrSpace space, const XrPosef& center, float radius,
                                                           float belowRad) {
    XrSwapchainSubImage subImage{};
    subImage.swapchain = swapchain_;
    subImage.imageRect.offset = {0, 0};
    subImage.imageRect.extent = {kWidth, kHeight};
    subImage.imageArrayIndex = 0;

    const float widthMeters = 2.0f * radius * std::tan(kWidthRad * 0.5f);
    const float heightMeters = widthMeters / kAspect;
    // メインの画面があれば、その下端から隙間と帯の半分だけさらに下へ振る
    const float tilt =
        belowRad > 0.0f ? belowRad + kGapRad + std::atan(heightMeters * 0.5f / radius) : 0.0f;
    // center の横軸（X）で下へ回した向き。帯はその向きの正面に、視線に正対させて置く
    const XrQuaternionf down = {std::sin(-tilt * 0.5f), 0.0f, 0.0f, std::cos(-tilt * 0.5f)};
    const XrQuaternionf orientation = MultiplyQuaternion(center.orientation, down);
    const XrVector3f forward = RotateVector(orientation, {0.0f, 0.0f, -radius});

    quad_ = {XR_TYPE_COMPOSITION_LAYER_QUAD};
    quad_.layerFlags = 0;
    quad_.space = space;
    quad_.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    quad_.subImage = subImage;
    quad_.pose.orientation = orientation;
    quad_.pose.position = {center.position.x + forward.x, center.position.y + forward.y,
                           center.position.z + forward.z};
    quad_.size = {widthMeters, heightMeters};
    return reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad_);
}
