#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// フェーズ2 ではキャプチャを書かない。画面内容は「連番画像」か「合成パターン」から作る。
// どちらも BGRA8（PC 側キャプチャと同じ並び）の width*height*4 バイトを返す。

namespace qvdp {

class FrameSource {
public:
    virtual ~FrameSource() = default;

    // frameIndex 番目の画面内容を返す。参照は次の Frame 呼び出しまで有効
    virtual const std::vector<uint8_t>& Frame(int frameIndex) = 0;

    int Width() const { return width_; }
    int Height() const { return height_; }

protected:
    int width_ = 0;
    int height_ = 0;
};

// PNG 連番。ファイル名昇順に読み、1 フレームで 1 枚進める（末尾まで行ったら先頭に戻る）
// 画像はすべて起動時に展開しておく。ループ中のデコードで送信間隔が揺れるのを避けるため
std::unique_ptr<FrameSource> OpenDirectorySource(const std::string& dir, int width, int height,
                                                 std::string* error);

// 合成パターンのシナリオ。変化率が大きく異なるものを並べてある
enum class SyntheticScenario {
    kIdle,    // 時計の秒だけが変わる。数タイル
    kTyping,  // 時計 + カーソル行にテキストが増えていく。十数タイル
    kWindow,  // 時計 + 矩形が移動する。数十タイル
    kFull,    // 画面全体のグラデーションが動く。全タイル
};

bool ParseSyntheticScenario(const std::string& name, SyntheticScenario* scenario);
const char* SyntheticScenarioName(SyntheticScenario scenario);

std::unique_ptr<FrameSource> OpenSyntheticSource(int width, int height, SyntheticScenario scenario);

}  // namespace qvdp
