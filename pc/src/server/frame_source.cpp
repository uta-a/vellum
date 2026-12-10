#include "frame_source.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
// 壊れた・悪意のある PNG で巨大な確保をしないよう、想定画面サイズより十分大きい値で打ち切る
#define STBI_MAX_DIMENSIONS 16384
#if defined(_MSC_VER)
// third_party のコードは /W4 の対象外にする
#pragma warning(push, 0)
#endif
#include "third_party/stb_image.h"
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace qvdp {
namespace {

// 連番画像を展開したまま持つ上限。PNG の枚数を間違えてメモリを食い尽くさないようにする
constexpr size_t kMaxPreloadBytes = 1024u * 1024u * 1024u;  // 1GiB

// stbi_failure_reason() は nullptr を返しうる
const char* FailureReason() {
    const char* reason = stbi_failure_reason();
    return reason != nullptr ? reason : "unknown error";
}

// BGRA8 の 1 ピクセルを作る。以降の描画はすべてこの並び（PC 側キャプチャと同じ）
constexpr uint32_t Bgra(uint8_t r, uint8_t g, uint8_t b) {
    return (static_cast<uint32_t>(0xffu) << 24) | (static_cast<uint32_t>(r) << 16) |
           (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
}

void FillRect(std::vector<uint8_t>& frame, int width, int height, int x, int y, int w, int h,
              uint32_t color) {
    const int x0 = std::max(0, x);
    const int y0 = std::max(0, y);
    const int x1 = std::min(width, x + w);
    const int y1 = std::min(height, y + h);
    for (int py = y0; py < y1; ++py) {
        uint8_t* row = frame.data() + (static_cast<size_t>(py) * width + x0) * 4;
        for (int px = x0; px < x1; ++px) {
            std::memcpy(row, &color, 4);
            row += 4;
        }
    }
}

// 5×7 のビットマップフォント。時計に必要な 0-9 と ':' だけ持つ
constexpr uint8_t kGlyphs[11][7] = {
    {0x0e, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0e},  // 0
    {0x04, 0x0c, 0x04, 0x04, 0x04, 0x04, 0x0e},  // 1
    {0x0e, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1f},  // 2
    {0x1f, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0e},  // 3
    {0x02, 0x06, 0x0a, 0x12, 0x1f, 0x02, 0x02},  // 4
    {0x1f, 0x10, 0x1e, 0x01, 0x01, 0x11, 0x0e},  // 5
    {0x06, 0x08, 0x10, 0x1e, 0x11, 0x11, 0x0e},  // 6
    {0x1f, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},  // 7
    {0x0e, 0x11, 0x11, 0x0e, 0x11, 0x11, 0x0e},  // 8
    {0x0e, 0x11, 0x11, 0x0f, 0x01, 0x02, 0x0c},  // 9
    {0x00, 0x04, 0x04, 0x00, 0x04, 0x04, 0x00},  // :
};

void DrawGlyph(std::vector<uint8_t>& frame, int width, int height, int x, int y, int glyph,
               int scale, uint32_t color) {
    if (glyph < 0 || glyph >= 11) {
        return;
    }
    for (int row = 0; row < 7; ++row) {
        for (int col = 0; col < 5; ++col) {
            if ((kGlyphs[glyph][row] >> (4 - col)) & 1) {
                FillRect(frame, width, height, x + col * scale, y + row * scale, scale, scale,
                         color);
            }
        }
    }
}

// HH:MM:SS を描く
void DrawClock(std::vector<uint8_t>& frame, int width, int height, int x, int y, int scale,
               uint32_t color) {
    const std::time_t now = std::time(nullptr);
    std::tm local{};
#if defined(_WIN32)
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    const int digits[8] = {local.tm_hour / 10, local.tm_hour % 10, 10, local.tm_min / 10,
                           local.tm_min % 10,  10,                 local.tm_sec / 10,
                           local.tm_sec % 10};
    int cursor = x;
    for (int i = 0; i < 8; ++i) {
        DrawGlyph(frame, width, height, cursor, y, digits[i], scale, color);
        cursor += 6 * scale;
    }
}

// 文字らしい形の塊を 1 つ描く。実際の字形は不要で、変化するタイルの数が
// 本物のテキスト入力に近ければよい
void DrawPseudoGlyph(std::vector<uint8_t>& frame, int width, int height, int x, int y,
                     uint32_t seed, uint32_t color) {
    uint32_t bits = seed * 2654435761u;
    for (int row = 0; row < 7; ++row) {
        for (int col = 0; col < 5; ++col) {
            bits = bits * 1664525u + 1013904223u;
            if ((bits >> 24) & 1) {
                FillRect(frame, width, height, x + col, y + row, 1, 1, color);
            }
        }
    }
}

class DirectorySource : public FrameSource {
public:
    bool Load(const std::string& dir, int width, int height, std::string* error);

    const std::vector<uint8_t>& Frame(int frameIndex) override {
        const size_t index = static_cast<size_t>(frameIndex) % frames_.size();
        return frames_[index];
    }

private:
    std::vector<std::vector<uint8_t>> frames_;
};

bool DirectorySource::Load(const std::string& dir, int width, int height, std::string* error) {
    width_ = width;
    height_ = height;

    std::error_code ec;
    std::vector<std::filesystem::path> paths;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        std::error_code statusError;
        if (!entry.is_regular_file(statusError) || statusError) {
            continue;
        }
        std::string ext = entry.path().extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (ext == ".png") {
            paths.push_back(entry.path());
        }
    }
    if (ec) {
        *error = "cannot read directory " + dir + ": " + ec.message();
        return false;
    }
    if (paths.empty()) {
        *error = "no PNG in " + dir;
        return false;
    }
    std::sort(paths.begin(), paths.end());

    const size_t frameBytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
    if (paths.size() > kMaxPreloadBytes / frameBytes) {
        char message[256];
        std::snprintf(message, sizeof(message),
                      "%zu images x %zu bytes exceeds the %zu MiB preload limit", paths.size(),
                      frameBytes, kMaxPreloadBytes / 1024 / 1024);
        *error = message;
        return false;
    }

    // ループ中のデコードで送信間隔が揺れないよう、起動時に全部展開しておく
    for (const std::filesystem::path& path : paths) {
        int imageWidth = 0;
        int imageHeight = 0;
        int channels = 0;
        stbi_uc* pixels =
            stbi_load(path.string().c_str(), &imageWidth, &imageHeight, &channels, 4);
        if (pixels == nullptr) {
            *error = "cannot decode " + path.string() + ": " + FailureReason();
            return false;
        }
        if (imageWidth != width || imageHeight != height) {
            char message[256];
            std::snprintf(message, sizeof(message), "%s is %dx%d; expected %dx%d",
                          path.string().c_str(), imageWidth, imageHeight, width, height);
            stbi_image_free(pixels);
            *error = message;
            return false;
        }

        // stb_image は RGBA、送るのは BGRA なので R と B を入れ替える。
        // 行の向きは上から下のまま（キャプチャと同じ）で、上下は Quest 側で扱う
        std::vector<uint8_t> frame(static_cast<size_t>(width) * height * 4);
        for (size_t i = 0; i < frame.size(); i += 4) {
            frame[i + 0] = pixels[i + 2];
            frame[i + 1] = pixels[i + 1];
            frame[i + 2] = pixels[i + 0];
            frame[i + 3] = 0xff;
        }
        stbi_image_free(pixels);
        frames_.push_back(std::move(frame));
    }
    return true;
}

class SyntheticSource : public FrameSource {
public:
    SyntheticSource(int width, int height, SyntheticScenario scenario)
        : scenario_(scenario), burstStart_(std::chrono::steady_clock::now()) {
        width_ = width;
        height_ = height;
        buffer_.resize(static_cast<size_t>(width) * height * 4);
    }

    const std::vector<uint8_t>& Frame(int frameIndex) override;

private:
    void DrawBackground();
    void DrawFullGradient(int frameIndex);
    void DrawTypingText(int frameIndex);
    const std::vector<uint8_t>& FrameBurst(int frameIndex);

    SyntheticScenario scenario_;
    std::vector<uint8_t> buffer_;
    // kBurst の前半/後半の切り替えは、--fps に依らず実時間 3 秒ごとにするため steady_clock を使う
    std::chrono::steady_clock::time_point burstStart_;
};

void SyntheticSource::DrawBackground() {
    // エディタ風の暗い背景と、左端の行番号カラム（静止部分）
    FillRect(buffer_, width_, height_, 0, 0, width_, height_, Bgra(30, 30, 30));
    FillRect(buffer_, width_, height_, 0, 0, 48, height_, Bgra(37, 37, 38));
    FillRect(buffer_, width_, height_, 0, 0, width_, 24, Bgra(60, 60, 60));
    for (int line = 0; line < (height_ - 40) / 14; ++line) {
        const int y = 32 + line * 14;
        // 行番号のかわりに固定パターンを置く
        FillRect(buffer_, width_, height_, 20, y + 2, 2 + (line % 3) * 6, 7, Bgra(110, 110, 110));
        // 既に入力済みの行。行ごとに長さを変えてテキストらしく見せる
        const int length = 30 + (line * 37) % 90;
        for (int c = 0; c < length; ++c) {
            DrawPseudoGlyph(buffer_, width_, height_, 56 + c * 6, y + 2,
                            static_cast<uint32_t>(line * 1000 + c), Bgra(200, 200, 200));
        }
    }
}

// 全タイルが毎フレーム変わる。斜めに流れるグラデーション
void SyntheticSource::DrawFullGradient(int frameIndex) {
    for (int y = 0; y < height_; ++y) {
        uint8_t* row = buffer_.data() + static_cast<size_t>(y) * width_ * 4;
        for (int x = 0; x < width_; ++x) {
            const uint32_t color =
                Bgra(static_cast<uint8_t>(x + y + frameIndex * 3),
                     static_cast<uint8_t>(y * 2 - frameIndex), static_cast<uint8_t>(x - y));
            std::memcpy(row + static_cast<size_t>(x) * 4, &color, 4);
        }
    }
}

// カーソル行に 1 フレームあたり 1 文字ずつ増やし、90 文字で折り返す（DrawBackground/DrawClock は
// 呼び出し側で描いてある前提。kTyping と kBurst の後半で共有する）
void SyntheticSource::DrawTypingText(int frameIndex) {
    const int y = 32 + ((frameIndex / 90) % 40) * 14;
    const int count = frameIndex % 90;
    for (int c = 0; c < count; ++c) {
        DrawPseudoGlyph(buffer_, width_, height_, 56 + c * 6, y + 2,
                        static_cast<uint32_t>(frameIndex / 90 * 1000 + c), Bgra(220, 220, 170));
    }
    // カーソル（点滅させて 1 タイルは必ず変える）
    if ((frameIndex / 5) % 2 == 0) {
        FillRect(buffer_, width_, height_, 56 + count * 6, y, 2, 11, Bgra(240, 240, 240));
    }
}

// 3 秒ごとに「全画面グラデーション + 上端の固定グレーパッチ」と「typing と同じ静止テキスト」を
// 交互に切り替える。--fps に依らせるため、切り替えは frameIndex ではなく実時間で判定する
const std::vector<uint8_t>& SyntheticSource::FrameBurst(int frameIndex) {
    const double elapsedSeconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - burstStart_).count();
    const long long periodIndex = static_cast<long long>(elapsedSeconds / 3.0);

    if (periodIndex % 2 == 0) {
        // 前半: ゲーム相当で圧縮が効きにくい、全画面が動くグラデーション
        DrawFullGradient(frameIndex);
        // 上端の固定位置に階調 16 / 128 / 235 の灰色パッチ（各 64x64 以上）。
        // HEVC の VUI（BT.709 limited range）確認用の目印
        FillRect(buffer_, width_, height_, 40, 40, 64, 64, Bgra(16, 16, 16));
        FillRect(buffer_, width_, height_, 140, 40, 64, 64, Bgra(128, 128, 128));
        FillRect(buffer_, width_, height_, 240, 40, 64, 64, Bgra(235, 235, 235));
    } else {
        // 後半: typing と同じ静止テキスト
        DrawBackground();
        DrawClock(buffer_, width_, height_, width_ - 130, 4, 2, Bgra(230, 230, 230));
        DrawTypingText(frameIndex);
    }
    return buffer_;
}

const std::vector<uint8_t>& SyntheticSource::Frame(int frameIndex) {
    if (scenario_ == SyntheticScenario::kFull) {
        DrawFullGradient(frameIndex);
        return buffer_;
    }

    if (scenario_ == SyntheticScenario::kBurst) {
        return FrameBurst(frameIndex);
    }

    DrawBackground();

    if (scenario_ == SyntheticScenario::kIdle) {
        // 完全に静止した画面。3 秒無変化で tile_batch が止まることの確認用
        return buffer_;
    }

    // 時計は毎秒 1 回、数タイルだけを変える
    DrawClock(buffer_, width_, height_, width_ - 130, 4, 2, Bgra(230, 230, 230));

    if (scenario_ == SyntheticScenario::kTyping) {
        DrawTypingText(frameIndex);
        return buffer_;
    }

    // kWindow: 矩形がゆっくり動く。数十タイルが変わる
    const int boxW = 420;
    const int boxH = 280;
    const int rangeX = std::max(1, width_ - boxW - 60);
    const int rangeY = std::max(1, height_ - boxH - 60);
    const int px = frameIndex * 7 % (rangeX * 2);
    const int py = frameIndex * 3 % (rangeY * 2);
    const int x = 50 + (px < rangeX ? px : rangeX * 2 - px);
    const int y = 30 + (py < rangeY ? py : rangeY * 2 - py);
    FillRect(buffer_, width_, height_, x, y, boxW, boxH, Bgra(45, 45, 48));
    FillRect(buffer_, width_, height_, x, y, boxW, 22, Bgra(0, 122, 204));
    FillRect(buffer_, width_, height_, x + 2, y + 24, boxW - 4, boxH - 26, Bgra(25, 25, 28));
    for (int line = 0; line < 12; ++line) {
        for (int c = 0; c < 40; ++c) {
            DrawPseudoGlyph(buffer_, width_, height_, x + 12 + c * 6, y + 34 + line * 14,
                            static_cast<uint32_t>(line * 77 + c), Bgra(190, 190, 190));
        }
    }
    return buffer_;
}

}  // namespace

std::unique_ptr<FrameSource> OpenDirectorySource(const std::string& dir, int width, int height,
                                                 std::string* error) {
    auto source = std::make_unique<DirectorySource>();
    if (!source->Load(dir, width, height, error)) {
        return nullptr;
    }
    return source;
}

bool ParseSyntheticScenario(const std::string& name, SyntheticScenario* scenario) {
    if (name == "idle") {
        *scenario = SyntheticScenario::kIdle;
    } else if (name == "typing") {
        *scenario = SyntheticScenario::kTyping;
    } else if (name == "window") {
        *scenario = SyntheticScenario::kWindow;
    } else if (name == "full") {
        *scenario = SyntheticScenario::kFull;
    } else if (name == "burst") {
        *scenario = SyntheticScenario::kBurst;
    } else {
        return false;
    }
    return true;
}

const char* SyntheticScenarioName(SyntheticScenario scenario) {
    switch (scenario) {
        case SyntheticScenario::kIdle:
            return "idle";
        case SyntheticScenario::kTyping:
            return "typing";
        case SyntheticScenario::kWindow:
            return "window";
        case SyntheticScenario::kFull:
            return "full";
        case SyntheticScenario::kBurst:
            return "burst";
    }
    return "unknown";
}

std::unique_ptr<FrameSource> OpenSyntheticSource(int width, int height,
                                                 SyntheticScenario scenario) {
    return std::make_unique<SyntheticSource>(width, height, scenario);
}

}  // namespace qvdp
