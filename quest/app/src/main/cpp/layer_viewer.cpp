#include "layer_viewer.h"

#include <GLES3/gl3.h>
#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>

#include "log.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
// 壊れた・悪意のある PNG で巨大な確保をしないよう、Quest の swapchain 上限より十分大きい値で打ち切る
#define STBI_MAX_DIMENSIONS 16384
#include "third_party/stb_image.h"

namespace {

constexpr size_t kNotUploaded = static_cast<size_t>(-1);
constexpr size_t kNoImage = static_cast<size_t>(-1);
constexpr float kPi = 3.14159265358979f;

bool HasPngExtension(const std::string& name) {
    if (name.size() < 4) {
        return false;
    }
    std::string ext = name.substr(name.size() - 4);
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext == ".png";
}

// 上から下の行順（PNG / stb_image の並び）を、下から上の行順に並べ替える。
//
// OpenGL ES ではテクスチャの最初の行（glTexSubImage2D に渡すバッファの先頭行, t=0）が
// テクスチャ座標の下端になる。OpenXR の GL / GLES swapchain もこの規約のまま扱われ、
// ランタイムはイメージの t=0 側をレイヤーの下端として表示する
// （hello_xr などの GL サンプルが Y 反転なしの射影でアイバッファを描いて正立表示されるのと同じ規約）。
// そのため PNG の行順のまま載せると上下逆になるので、アップロード前に反転しておく。
// 実機ではテストパターン左上の赤マーカーが左上に見えることで向きを確認できる。
void FlipRows(std::vector<uint8_t>* rgba, int width, int height) {
    const size_t rowBytes = static_cast<size_t>(width) * 4;
    for (int top = 0, bottom = height - 1; top < bottom; ++top, --bottom) {
        std::swap_ranges(rgba->begin() + top * rowBytes, rgba->begin() + (top + 1) * rowBytes,
                         rgba->begin() + bottom * rowBytes);
    }
}

const char* FormatName(int64_t format) {
    switch (format) {
        case GL_SRGB8_ALPHA8: return "GL_SRGB8_ALPHA8";
        case GL_RGBA8: return "GL_RGBA8";
        default: return "other";
    }
}

bool HasGlExtension(const char* name) {
    const GLubyte* extensions = glGetString(GL_EXTENSIONS);
    if (extensions == nullptr) {
        return false;
    }
    return strstr(reinterpret_cast<const char*>(extensions), name) != nullptr;
}

int64_t NowMicros() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

}  // namespace

XrPosef MakeYawOnlyPose(const XrPosef& head, float* yawDeg) {
    // OpenXR は右手系・+Y 上・-Z 前方。頭部の前方ベクトル（回転後の -Z 軸）を水平面へ投影して yaw を求める
    const XrQuaternionf& q = head.orientation;
    const float forwardX = -2.0f * (q.x * q.z + q.w * q.y);
    const float forwardZ = -(1.0f - 2.0f * (q.x * q.x + q.y * q.y));
    // 真上・真下を向いていて水平成分が無い場合は yaw 0 とする
    const float yaw = (std::hypot(forwardX, forwardZ) > 1e-4f) ? std::atan2(-forwardX, -forwardZ) : 0.0f;

    XrPosef pose{};
    pose.orientation = {0.0f, std::sin(yaw * 0.5f), 0.0f, std::cos(yaw * 0.5f)};
    pose.position = head.position;
    if (yawDeg != nullptr) {
        *yawDeg = yaw * 180.0f / kPi;
    }
    return pose;
}

void LayerViewer::Init(XrSession session, uint32_t maxWidth, uint32_t maxHeight) {
    session_ = session;
    maxWidth_ = maxWidth;
    maxHeight_ = maxHeight;

    // 幅が 4 の倍数でない画像でも行がずれないように
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

    uint32_t count = 0;
    if (XR_FAILED(xrEnumerateSwapchainFormats(session_, 0, &count, nullptr))) {
        LOGW("xrEnumerateSwapchainFormats failed");
        return;
    }
    std::vector<int64_t> formats(count);
    if (XR_FAILED(xrEnumerateSwapchainFormats(session_, count, &count, formats.data()))) {
        LOGW("xrEnumerateSwapchainFormats failed");
        return;
    }
    for (int64_t format : {static_cast<int64_t>(GL_SRGB8_ALPHA8), static_cast<int64_t>(GL_RGBA8)}) {
        const bool supported = std::find(formats.begin(), formats.end(), format) != formats.end();
        LOGI("swapchain format %s: %s", FormatName(format), supported ? "supported" : "NOT supported");
    }

    // 受信タイルは BGRA8 で届く。GL_EXT_texture_format_BGRA8888 があっても GL_BGRA_EXT を
    // glTexSubImage2D の format に使えるのはテクスチャの内部フォーマットが GL_BGRA_EXT のときだけで、
    // OpenXR の swapchain は GL_SRGB8_ALPHA8 / GL_RGBA8 なので使えない。
    // そのため拡張の有無にかかわらず受信スレッド側で BGRA→RGBA に変換する（記録用にログだけ残す）
    LOGI("GL_EXT_texture_format_BGRA8888: %s (tiles are converted to RGBA on the receive thread either way)",
         HasGlExtension("GL_EXT_texture_format_BGRA8888") ? "supported" : "NOT supported");
}

void LayerViewer::LoadImages(const char* dir) {
    images_.clear();
    decoded_.clear();
    decodedIndex_ = kNoImage;
    decodeFailedIndex_ = kNoImage;

    std::vector<std::string> names;
    if (dir != nullptr) {
        // 置き場所が分かるよう、無ければ作っておく（app-specific dir なので権限不要）
        if (mkdir(dir, 0775) != 0 && errno != EEXIST) {
            LOGW("mkdir %s failed: %s", dir, strerror(errno));
        }
        if (DIR* d = opendir(dir)) {
            while (dirent* entry = readdir(d)) {
                if (HasPngExtension(entry->d_name)) {
                    names.emplace_back(entry->d_name);
                }
            }
            closedir(d);
        } else {
            LOGW("opendir %s failed: %s", dir, strerror(errno));
        }
        std::sort(names.begin(), names.end());
    }

    // ここではヘッダーから寸法だけを読み、ピクセルは表示するときに EnsureDecoded で展開する
    for (const std::string& name : names) {
        const std::string path = std::string(dir) + "/" + name;
        int width = 0;
        int height = 0;
        int channels = 0;
        if (!stbi_info(path.c_str(), &width, &height, &channels)) {
            LOGW("skip %s: not a readable PNG (%s)", path.c_str(), stbi_failure_reason());
            continue;
        }
        if (width <= 0 || height <= 0 || width > STBI_MAX_DIMENSIONS || height > STBI_MAX_DIMENSIONS ||
            (maxWidth_ > 0 && static_cast<uint32_t>(width) > maxWidth_) ||
            (maxHeight_ > 0 && static_cast<uint32_t>(height) > maxHeight_)) {
            LOGW("skip %s: %dx%d exceeds maxSwapchainImage %ux%u", path.c_str(), width, height, maxWidth_,
                 maxHeight_);
            continue;
        }
        Image image;
        image.name = name;
        image.path = path;
        image.width = width;
        image.height = height;
        LOGI("image[%zu] %s %dx%d (channels=%d)", images_.size(), name.c_str(), width, height, channels);
        images_.push_back(std::move(image));
    }

    if (images_.empty()) {
        LOGI("no usable PNG in %s; showing the built-in test pattern", dir != nullptr ? dir : "(none)");
        Image image;
        image.name = "(test pattern)";
        image.width = 1280;
        image.height = 800;
        images_.push_back(std::move(image));
    }
}

bool LayerViewer::EnsureDecoded(size_t index) {
    if (index == decodedIndex_) {
        return true;
    }
    if (index == decodeFailedIndex_) {
        return false;
    }

    // 前の画像を先に解放してから展開し、同時に 2 枚ぶんのメモリを持たないようにする
    decoded_.clear();
    decoded_.shrink_to_fit();
    decodedIndex_ = kNoImage;

    const Image& image = images_[index];
    if (image.path.empty()) {
        decoded_ = MakeTestPattern(image.width, image.height);
    } else {
        int width = 0;
        int height = 0;
        int channels = 0;
        stbi_uc* pixels = stbi_load(image.path.c_str(), &width, &height, &channels, 4);
        if (pixels == nullptr || width != image.width || height != image.height) {
            // 列挙後にファイルが差し替えられた場合も含めて失敗扱いにする
            LOGE("failed to decode %s: %s", image.path.c_str(),
                 pixels == nullptr ? stbi_failure_reason() : "size changed after listing");
            stbi_image_free(pixels);
            decodeFailedIndex_ = index;
            return false;
        }
        decoded_.assign(pixels, pixels + static_cast<size_t>(width) * height * 4);
        stbi_image_free(pixels);
        FlipRows(&decoded_, width, height);
    }
    decodedIndex_ = index;
    decodeFailedIndex_ = kNoImage;
    return true;
}

std::vector<uint8_t> LayerViewer::MakeTestPattern(int width, int height) {
    std::vector<uint8_t> rgba(static_cast<size_t>(width) * height * 4);

    const int steps = 16;
    const int marker = 48;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            uint8_t r;
            uint8_t g;
            uint8_t b;
            if (y < height / 2) {
                // 上半分: 1px チェッカー（コンポジタの再サンプリングでどれだけ潰れるかを見る）
                r = g = b = ((x + y) % 2 == 0) ? 255 : 0;
            } else {
                // 下半分: 16 段のグレー階調（srgb 切替でガンマ差を見る）
                const int step = x * steps / width;
                r = g = b = static_cast<uint8_t>(step * 255 / (steps - 1));
            }
            // 向き確認用マーカー: 左上が赤、右上が緑
            if (y < marker && x < marker) {
                r = 255; g = 0; b = 0;
            } else if (y < marker && x >= width - marker) {
                r = 0; g = 255; b = 0;
            }
            uint8_t* p = &rgba[(static_cast<size_t>(y) * width + x) * 4];
            p[0] = r;
            p[1] = g;
            p[2] = b;
            p[3] = 255;
        }
    }
    // 上から下の順で描いたので、PNG と同じく GL の行順へ直す
    FlipRows(&rgba, width, height);
    return rgba;
}

void LayerViewer::Shutdown() {
    DestroySwapchain();
}

bool LayerViewer::CreateSwapchain(int width, int height, int64_t format) {
    DestroySwapchain();

    if (static_cast<uint32_t>(width) > maxWidth_ || static_cast<uint32_t>(height) > maxHeight_) {
        LOGW("image %dx%d exceeds maxSwapchainImage %ux%u", width, height, maxWidth_, maxHeight_);
    }

    XrSwapchainCreateInfo createInfo{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    createInfo.usageFlags = XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT |
                            XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    createInfo.format = format;
    createInfo.sampleCount = 1;
    createInfo.width = static_cast<uint32_t>(width);
    createInfo.height = static_cast<uint32_t>(height);
    createInfo.faceCount = 1;
    createInfo.arraySize = 1;
    createInfo.mipCount = 1;
    if (XR_FAILED(xrCreateSwapchain(session_, &createInfo, &swapchain_))) {
        LOGE("xrCreateSwapchain %dx%d %s failed", width, height, FormatName(format));
        swapchain_ = XR_NULL_HANDLE;
        return false;
    }

    uint32_t count = 0;
    if (XR_FAILED(xrEnumerateSwapchainImages(swapchain_, 0, &count, nullptr))) {
        DestroySwapchain();
        return false;
    }
    swapchainImages_.assign(count, XrSwapchainImageOpenGLESKHR{XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
    if (XR_FAILED(xrEnumerateSwapchainImages(
            swapchain_, count, &count,
            reinterpret_cast<XrSwapchainImageBaseHeader*>(swapchainImages_.data())))) {
        DestroySwapchain();
        return false;
    }

    swapchainWidth_ = width;
    swapchainHeight_ = height;
    swapchainFormat_ = format;
    uploadedImage_.assign(count, kNotUploaded);
    imageGeneration_.assign(count, 0);
    LOGI("swapchain created: %dx%d %s images=%u", width, height, FormatName(format), count);
    return true;
}

void LayerViewer::DestroySwapchain() {
    if (swapchain_ != XR_NULL_HANDLE) {
        xrDestroySwapchain(swapchain_);
        swapchain_ = XR_NULL_HANDLE;
    }
    swapchainImages_.clear();
    uploadedImage_.clear();
    imageGeneration_.clear();
    swapchainWidth_ = 0;
    swapchainHeight_ = 0;
    swapchainFormat_ = 0;
}

void LayerViewer::SetNetMode(bool netMode) {
    if (netMode_ == netMode) {
        return;
    }
    // 切替前のイメージには前のモードの内容が残っているため、作り直して全イメージを書き直させる
    DestroySwapchain();
    netMode_ = netMode;
    // 取り込んだまま提出していないタイルの時刻を、静止画モードをまたいで持ち越さない
    netLatency_.Reset();
    LOGI("viewer mode: %s", netMode ? "network" : "still image");
}

bool LayerViewer::PrepareFrame(size_t imageIndex, bool srgb) {
    if (imageIndex >= images_.size()) {
        return false;
    }
    SetNetMode(false);
    if (!EnsureDecoded(imageIndex)) {
        return false;
    }
    const Image& image = images_[imageIndex];
    const int64_t format = srgb ? GL_SRGB8_ALPHA8 : GL_RGBA8;

    // サイズかフォーマットが変わったときだけ作り直す
    if (swapchain_ == XR_NULL_HANDLE || image.width != swapchainWidth_ || image.height != swapchainHeight_ ||
        format != swapchainFormat_) {
        if (image.width == failedWidth_ && image.height == failedHeight_ && format == failedFormat_) {
            return false;
        }
        if (!CreateSwapchain(image.width, image.height, format)) {
            failedWidth_ = image.width;
            failedHeight_ = image.height;
            failedFormat_ = format;
            return false;
        }
        failedWidth_ = 0;
        failedHeight_ = 0;
        failedFormat_ = 0;
    }

    XrSwapchainImageAcquireInfo acquireInfo{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    uint32_t index = 0;
    if (XR_FAILED(xrAcquireSwapchainImage(swapchain_, &acquireInfo, &index))) {
        LOGE("xrAcquireSwapchainImage failed");
        return false;
    }
    XrSwapchainImageWaitInfo waitInfo{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    waitInfo.timeout = XR_INFINITE_DURATION;
    if (XR_FAILED(xrWaitSwapchainImage(swapchain_, &waitInfo))) {
        // acquire 済みのイメージを release できない状態なので swapchain ごと捨て、次フレームで作り直す
        LOGE("xrWaitSwapchainImage failed; recreating the swapchain");
        DestroySwapchain();
        return false;
    }

    // 静止画なので、各 swapchain イメージには画像が変わったときに 1 回だけ書き込めばよい。
    // 書き込みは仕様上アプリがイメージを保持している acquire〜release の間に限られるため、
    // 毎フレーム acquire したイメージが未書き込みならその場でアップロードする。
    // swapchain のイメージ数ぶんのフレームが過ぎれば全イメージが揃い、以降はアップロードしない。
    if (uploadedImage_[index] != imageIndex) {
        // 以前の呼び出しで残ったエラーをアップロードの失敗と誤認しないよう、先に空にする
        while (glGetError() != GL_NO_ERROR) {
        }
        glBindTexture(GL_TEXTURE_2D, swapchainImages_[index].image);
        // 内部フォーマットが GL_SRGB8_ALPHA8 でも GL_RGBA8 でも、PNG の 8bit 値をそのまま書き込む。
        // SRGB8_ALPHA8 ならコンポジタが sRGB→linear 変換して表示し、RGBA8 なら linear 値として扱われる
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, image.width, image.height, GL_RGBA, GL_UNSIGNED_BYTE,
                        decoded_.data());
        glBindTexture(GL_TEXTURE_2D, 0);
        // release 後にコンポジタが読む前に書き込みを完了させる
        glFinish();
        const GLenum error = glGetError();
        if (error != GL_NO_ERROR) {
            LOGE("glTexSubImage2D failed: 0x%x", error);
        } else {
            uploadedImage_[index] = imageIndex;
        }
    }

    XrSwapchainImageReleaseInfo releaseInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    if (XR_FAILED(xrReleaseSwapchainImage(swapchain_, &releaseInfo))) {
        LOGE("xrReleaseSwapchainImage failed");
        return false;
    }
    layerWidth_ = image.width;
    layerHeight_ = image.height;
    return uploadedImage_[index] == imageIndex;
}

size_t LayerViewer::MergeNetTiles(const std::vector<NetTile>& tiles) {
    size_t merged = 0;
    for (const NetTile& tile : tiles) {
        // 受信スレッドで検証済みだが、config 切替と取り違えないよう寸法をここでも確かめる
        if (tile.x < 0 || tile.y < 0 || tile.x >= netConfig_.tilesX || tile.y >= netConfig_.tilesY) {
            continue;
        }
        const int expectedWidth = netConfig_.TileWidth(tile.x);
        const int expectedHeight = netConfig_.TileHeight(tile.y);
        if (tile.width != expectedWidth || tile.height != expectedHeight ||
            tile.rgba.size() != static_cast<size_t>(expectedWidth) * expectedHeight * 4) {
            continue;
        }

        // タイルは GL の行順（下から上）で届くので、画面の下端からの行番号へそのまま写す
        const size_t rowBytes = static_cast<size_t>(tile.width) * 4;
        const int firstRow = netConfig_.height - tile.y * netConfig_.tileSize - tile.height;
        const size_t xBytes = static_cast<size_t>(tile.x) * netConfig_.tileSize * 4;
        const size_t strideBytes = static_cast<size_t>(netConfig_.width) * 4;
        for (int row = 0; row < tile.height; ++row) {
            memcpy(netPixels_.data() + (static_cast<size_t>(firstRow + row) * strideBytes) + xBytes,
                   tile.rgba.data() + static_cast<size_t>(row) * rowBytes, rowBytes);
        }
        tileGeneration_[static_cast<size_t>(tile.y) * netConfig_.tilesX + tile.x] = netGeneration_;
        ++merged;

        // 遅延の統計用。提出したフレームの xrEndFrame の後に ReportNetLatency でまとめて報告する
        netLatency_.Add(tile.receivedMicros);
    }
    return merged;
}

void LayerViewer::UploadNetRegion(int x, int y, int width, int height) {
    // netPixels_ の部分矩形をコピーせずに渡す（GLES 3.0 の UNPACK_ROW_LENGTH / SKIP_*）
    glPixelStorei(GL_UNPACK_ROW_LENGTH, netConfig_.width);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, x);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, y);
    glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, width, height, GL_RGBA, GL_UNSIGNED_BYTE, netPixels_.data());
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
}

bool LayerViewer::AcquireNetImage(uint32_t* index) {
    XrSwapchainImageAcquireInfo acquireInfo{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    if (XR_FAILED(xrAcquireSwapchainImage(swapchain_, &acquireInfo, index))) {
        // acquire はタイルの取り出しより前に行うので、失敗したまま return し続けると config の変更も
        // 取り込めず回復しない。wait の失敗と同じく swapchain ごと捨て、次フレームで作り直す
        LOGE("xrAcquireSwapchainImage failed; recreating the swapchain");
        DestroySwapchain();
        return false;
    }
    XrSwapchainImageWaitInfo waitInfo{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    waitInfo.timeout = XR_INFINITE_DURATION;
    if (XR_FAILED(xrWaitSwapchainImage(swapchain_, &waitInfo))) {
        LOGE("xrWaitSwapchainImage failed; recreating the swapchain");
        DestroySwapchain();
        return false;
    }
    return true;
}

bool LayerViewer::ReleaseNetImage() {
    XrSwapchainImageReleaseInfo releaseInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    if (XR_FAILED(xrReleaseSwapchainImage(swapchain_, &releaseInfo))) {
        LOGE("xrReleaseSwapchainImage failed");
        return false;
    }
    return true;
}

bool LayerViewer::PrepareNetFrame(NetClient* net, bool srgb) {
    const int64_t format = srgb ? GL_SRGB8_ALPHA8 : GL_RGBA8;

    // 保留タイルの取り出しは、このフレームで待たされうる処理をすべて済ませた後に行う。
    //
    // xrWaitFrame が返った時点でこのフレームの predictedDisplayTime は決まっていて、そこから
    // xrEndFrame までの間に取り出したタイルはどれも同じ表示時刻に乗る。取り出しが遅いほど、
    // それまでに届いたタイルを次のフレームへ回さずに済む（1 フレーム = 90Hz で 11ms 早く出せる）。
    // 候補を早い順に並べると xrWaitFrame の直後 < xrBeginFrame の後 < xrAcquireSwapchainImage /
    // xrWaitSwapchainImage の後で、最後の wait はコンポジタがイメージを返すまで待つことがある。
    // 取り出した後に残るのは CPU 側コピーへの取り込みと変化した行ぶんの glTexSubImage2D だけで、
    // 部分更新なら 1ms に満たないので、ここまで遅らせてもフレームの締切は逃さない。
    // よって、今の構成の swapchain があれば先に acquire / wait を済ませてから取り出す。
    // config が変わっていたらそのイメージは書かずに返して作り直す（config の変更はまれなので、
    // そのフレームだけ acquire が 2 回になっても構わない）
    uint32_t index = 0;
    bool acquired = false;
    if (netMode_ && swapchain_ != XR_NULL_HANDLE && netConfig_.width == swapchainWidth_ &&
        netConfig_.height == swapchainHeight_ && format == swapchainFormat_) {
        if (!AcquireNetImage(&index)) {
            return false;
        }
        acquired = true;
    }

    // netUpdate_ は使い回す。前フレームのタイルのバッファが NetClient 側で再利用される
    if (!net->TakeUpdate(&netUpdate_)) {
        // config 未受信（未接続を含む）。出せるものが無いのでレイヤーを提出しない。
        // 一度 config を受け取った後は切断中でも true が返り、最後の画面を出し続ける
        if (acquired) {
            ReleaseNetImage();
        }
        return false;
    }
    // acquire 済みなら既にネットワークモードなので、ここで swapchain が捨てられることはない
    SetNetMode(true);

    if (netUpdate_.configSeq != netConfigSeq_) {
        const qvdp::ScreenConfig& config = netUpdate_.config;
        // 受信側で検証済みだが、0 が紛れるとゼロ除算や空バッファになるのでここでも確かめる
        if (config.width <= 0 || config.height <= 0 || config.tileSize <= 0 || config.tilesX <= 0 ||
            config.tilesY <= 0) {
            LOGE("ignoring an invalid net config: %dx%d tile=%d tiles=%dx%d", config.width, config.height,
                 config.tileSize, config.tilesX, config.tilesY);
            if (acquired) {
                ReleaseNetImage();
            }
            return false;
        }
        if (acquired) {
            // 前の構成のイメージには書かずに返す。swapchain は下で作り直す
            ReleaseNetImage();
            acquired = false;
        }
        // 画面サイズが変わったので、CPU 側のコピーと世代をすべて捨てて作り直す
        netConfigSeq_ = netUpdate_.configSeq;
        netConfig_ = config;
        netPixels_.assign(static_cast<size_t>(netConfig_.width) * netConfig_.height * 4, 0);
        tileGeneration_.assign(netConfig_.TileCount(), 0);
        // 世代 1 は「まだタイルが 1 枚も届いていない（全面黒）」の状態
        netGeneration_ = 1;
        // 前の構成で取り込んだまま提出していないタイルは、もう表示されない
        netLatency_.Reset();
        DestroySwapchain();
    }

    // swapchain の用意より先に取り込む。以降で失敗して return しても、受け取ったタイルを取りこぼさない
    if (!netUpdate_.tiles.empty()) {
        ++netGeneration_;
        const size_t merged = MergeNetTiles(netUpdate_.tiles);
        if (merged != netUpdate_.tiles.size()) {
            LOGW("dropped %zu of %zu tiles that do not match the current config",
                 netUpdate_.tiles.size() - merged, netUpdate_.tiles.size());
        }
    }

    if (!acquired) {
        if (swapchain_ == XR_NULL_HANDLE || netConfig_.width != swapchainWidth_ ||
            netConfig_.height != swapchainHeight_ || format != swapchainFormat_) {
            if (netConfig_.width == failedWidth_ && netConfig_.height == failedHeight_ &&
                format == failedFormat_) {
                return false;
            }
            if (!CreateSwapchain(netConfig_.width, netConfig_.height, format)) {
                failedWidth_ = netConfig_.width;
                failedHeight_ = netConfig_.height;
                failedFormat_ = format;
                return false;
            }
            failedWidth_ = 0;
            failedHeight_ = 0;
            failedFormat_ = 0;
        }
        if (!AcquireNetImage(&index)) {
            return false;
        }
    }

    const uint64_t applied = imageGeneration_[index];
    if (applied < netGeneration_) {
        const int64_t start = NowMicros();
        // 以前の呼び出しで残ったエラーをアップロードの失敗と誤認しないよう、先に空にする
        while (glGetError() != GL_NO_ERROR) {
        }
        glBindTexture(GL_TEXTURE_2D, swapchainImages_[index].image);

        size_t uploadedTiles = 0;
        if (applied == 0) {
            // このイメージに書くのは初めてなので、未受信の黒も含めて画面全体を 1 回貼る
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, netConfig_.width, netConfig_.height, GL_RGBA,
                            GL_UNSIGNED_BYTE, netPixels_.data());
            uploadedTiles = tileGeneration_.size();
        } else {
            // 同じタイル行で連続して未適用のタイルは 1 つの矩形にまとめて貼る。
            // 同じ行のタイルは高さも y オフセットも同じなので、幅を伸ばすだけで 1 回の転送にできる
            for (int tileY = 0; tileY < netConfig_.tilesY; ++tileY) {
                const size_t rowBase = static_cast<size_t>(tileY) * netConfig_.tilesX;
                const int height = netConfig_.TileHeight(tileY);
                const int y = netConfig_.height - tileY * netConfig_.tileSize - height;
                int runStart = -1;
                for (int tileX = 0; tileX <= netConfig_.tilesX; ++tileX) {
                    const bool needsUpload =
                        tileX < netConfig_.tilesX && tileGeneration_[rowBase + tileX] > applied;
                    if (needsUpload) {
                        if (runStart < 0) {
                            runStart = tileX;
                        }
                        continue;
                    }
                    if (runStart < 0) {
                        continue;
                    }
                    const int lastX = tileX - 1;
                    const int x = runStart * netConfig_.tileSize;
                    const int width = lastX * netConfig_.tileSize + netConfig_.TileWidth(lastX) - x;
                    UploadNetRegion(x, y, width, height);
                    uploadedTiles += static_cast<size_t>(lastX - runStart + 1);
                    runStart = -1;
                }
            }
        }

        glBindTexture(GL_TEXTURE_2D, 0);
        // glFinish は入れない。xrReleaseSwapchainImage までにランタイムが同期する
        const GLenum error = glGetError();
        if (error != GL_NO_ERROR) {
            LOGE("glTexSubImage2D failed: 0x%x", error);
        } else {
            imageGeneration_[index] = netGeneration_;
        }
        net->ReportApply(uploadedTiles, NowMicros() - start);
    }

    if (!ReleaseNetImage()) {
        return false;
    }
    layerWidth_ = netConfig_.width;
    layerHeight_ = netConfig_.height;
    return imageGeneration_[index] != 0;
}

void LayerViewer::ReportNetLatency(NetClient* net, bool submitted, int64_t endMicros, bool hasDisplay,
                                   int64_t displayMicros) {
    // 提出しなかったフレームでは、取り込んだタイルはまだ表示されていない。次に提出したフレームで数える
    if (!submitted || netLatency_.tiles() == 0) {
        return;
    }
    net->ReportLatency(netLatency_.Take(endMicros, hasDisplay, displayMicros));
}

const XrCompositionLayerBaseHeader* LayerViewer::BuildLayer(XrSpace space, const XrPosef& center,
                                                            const LayerOptions& options) {
    XrSwapchainSubImage subImage{};
    subImage.swapchain = swapchain_;
    subImage.imageRect.offset = {0, 0};
    subImage.imageRect.extent = {layerWidth_, layerHeight_};
    subImage.imageArrayIndex = 0;

    const void* next = nullptr;
    if (options.useLayerSettings) {
        XrCompositionLayerSettingsFlagsFB flags = 0;
        if (options.qualityFlags & 0x1) {
            flags |= XR_COMPOSITION_LAYER_SETTINGS_NORMAL_SHARPENING_BIT_FB;
        }
        if (options.qualityFlags & 0x2) {
            flags |= XR_COMPOSITION_LAYER_SETTINGS_NORMAL_SUPER_SAMPLING_BIT_FB;
        }
        settings_ = {XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB};
        settings_.layerFlags = flags;
        next = &settings_;
    }

    // XR_COMPOSITION_LAYER_CORRECT_CHROMATIC_ABERRATION_BIT は openxr.h で非推奨
    // （「should not be used」）とされているため付けない。
    // アルファブレンドは不要（不透明な画像 1 枚）なので layerFlags は 0。
    const float aspectRatio = static_cast<float>(layerWidth_) / static_cast<float>(layerHeight_);

    if (options.useCylinder) {
        // シリンダーは pose が円筒の中心で、その -Z 方向に radius 離れた位置へ画像の中心が来る
        cylinder_ = {XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};
        cylinder_.next = next;
        cylinder_.layerFlags = 0;
        cylinder_.space = space;
        cylinder_.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        cylinder_.subImage = subImage;
        cylinder_.pose = center;
        cylinder_.radius = options.radius;
        cylinder_.centralAngle = options.centralAngleRad;
        // 高さ = radius * centralAngle / aspectRatio
        cylinder_.aspectRatio = aspectRatio;
        return reinterpret_cast<const XrCompositionLayerBaseHeader*>(&cylinder_);
    }

    // quad は pose が板の中心なので、center の yaw 方向に radius だけ前へ出す。
    // center.orientation は yaw のみ (0, sin(θ/2), 0, cos(θ/2)) なので、-Z を回すと (-sinθ, 0, -cosθ)
    const XrQuaternionf& q = center.orientation;
    const float sinYaw = 2.0f * q.y * q.w;
    const float cosYaw = 1.0f - 2.0f * q.y * q.y;
    // シリンダーと同じ水平視野角を占める幅にする（中心付近の ppd は quad の方がわずかに高くなる）
    // 180° に近づくと幅が発散するので 170° で頭打ちにする
    const float quadAngle = std::min(options.centralAngleRad, 170.0f * kPi / 180.0f);
    const float width = 2.0f * options.radius * std::tan(quadAngle * 0.5f);

    quad_ = {XR_TYPE_COMPOSITION_LAYER_QUAD};
    quad_.next = next;
    quad_.layerFlags = 0;
    quad_.space = space;
    quad_.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    quad_.subImage = subImage;
    quad_.pose.orientation = center.orientation;
    quad_.pose.position = {center.position.x - options.radius * sinYaw, center.position.y,
                           center.position.z - options.radius * cosYaw};
    quad_.size = {width, width / aspectRatio};
    return reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad_);
}
