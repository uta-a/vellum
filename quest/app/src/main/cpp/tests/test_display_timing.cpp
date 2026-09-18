// リフレッシュレートの選択と、受信から表示までの遅延の集計を、GL / OpenXR なしでホスト上から検証する
#undef NDEBUG
#include <cassert>
#include <cmath>
#include <cstdio>
#include <vector>

#include "display_timing.h"

namespace {

bool Near(double a, double b) {
    return std::fabs(a - b) < 1e-9;
}

void TestSelectRefreshRate() {
    // 実機の列挙順は昇順とは限らないので、わざと崩して並べる
    const std::vector<float> rates = {90.0f, 72.0f, 120.0f, 80.0f};
    bool matched = false;

    // 0（既定）と負の値は最大
    assert(SelectRefreshRate(rates, 0, &matched) == 120.0f && matched);
    assert(SelectRefreshRate(rates, -1, &matched) == 120.0f && matched);

    // 一致するレートがあればそれ
    assert(SelectRefreshRate(rates, 72, &matched) == 72.0f && matched);
    assert(SelectRefreshRate(rates, 90, &matched) == 90.0f && matched);
    assert(SelectRefreshRate(rates, 120, &matched) == 120.0f && matched);

    // ランタイムが小数で返しても ±0.5Hz 以内なら一致とみなす
    const std::vector<float> fractional = {72.0f, 89.5f, 119.6f};
    assert(SelectRefreshRate(fractional, 90, &matched) == 89.5f && matched);
    assert(SelectRefreshRate(fractional, 120, &matched) == 119.6f && matched);
    // 0.5Hz を超えてずれていれば一致しない
    const std::vector<float> offByMore = {72.0f, 89.4f};
    assert(SelectRefreshRate(offByMore, 90, &matched) == 89.4f && !matched);

    // 一致しなければ最大
    assert(SelectRefreshRate(rates, 60, &matched) == 120.0f && !matched);
    assert(SelectRefreshRate(rates, 144, &matched) == 120.0f && !matched);

    // 列挙できなかったら 0（要求しない）
    assert(SelectRefreshRate({}, 0, &matched) == 0.0f && !matched);
    assert(SelectRefreshRate({}, 90, &matched) == 0.0f && !matched);
}

void TestLatencyAccumulator() {
    LatencyAccumulator accumulator;

    // 何も溜まっていなければ空の結果
    NetLatency empty = accumulator.Take(1000, true, 2000);
    assert(empty.tiles == 0 && empty.displayTiles == 0 && empty.endSumMicros == 0);
    assert(Near(empty.EndAverageMs(), 0.0) && Near(empty.DisplayAverageMs(), 0.0));

    // 受信時刻は順不同でよい（同じ 1 フレームに複数パケットのタイルが混ざる）。
    // 単調クロックの絶対値は大きいので、桁あふれしないことも兼ねて起動から数日ぶんの値を使う
    const int64_t base = 300ll * 24 * 3600 * 1000 * 1000;
    accumulator.Add(base + 2000);
    accumulator.Add(base + 1000);
    accumulator.Add(base + 3000);
    assert(accumulator.tiles() == 3);

    // xrEndFrame が base+11000、表示予定が base+25000
    NetLatency latency = accumulator.Take(base + 11000, true, base + 25000);
    // end: 9000 + 10000 + 8000 = 27000、最大は最も古い base+1000 から 10000
    assert(latency.tiles == 3);
    assert(latency.endSumMicros == 27000);
    assert(latency.endMaxMicros == 10000);
    assert(Near(latency.EndAverageMs(), 9.0));
    // display: 23000 + 24000 + 22000 = 69000、最大 24000
    assert(latency.displayTiles == 3);
    assert(latency.displaySumMicros == 69000);
    assert(latency.displayMaxMicros == 24000);
    assert(Near(latency.DisplayAverageMs(), 23.0));

    // Take で空に戻る
    assert(accumulator.tiles() == 0);
    assert(accumulator.Take(base + 50000, true, base + 60000).tiles == 0);

    // 表示予定時刻を単調クロックに直せないフレームは display を数えない
    accumulator.Add(base + 100000);
    NetLatency noDisplay = accumulator.Take(base + 104000, false, 0);
    assert(noDisplay.tiles == 1 && noDisplay.endSumMicros == 4000 && noDisplay.endMaxMicros == 4000);
    assert(noDisplay.displayTiles == 0 && noDisplay.displaySumMicros == 0);

    // Reset は溜めた分を捨てる
    accumulator.Add(base);
    accumulator.Reset();
    assert(accumulator.tiles() == 0);
    assert(accumulator.Take(base + 1000, true, base + 2000).tiles == 0);

    // 1 秒ぶんの集計: display の平均は display を数えたタイル数で割る（全タイル数で割ると小さく出る）
    NetLatency total;
    total.Merge(latency);
    total.Merge(noDisplay);
    assert(total.tiles == 4);
    assert(total.endSumMicros == 31000);
    assert(total.endMaxMicros == 10000);
    assert(Near(total.EndAverageMs(), 7.75));
    assert(total.displayTiles == 3);
    assert(total.displaySumMicros == 69000);
    assert(total.displayMaxMicros == 24000);
    assert(Near(total.DisplayAverageMs(), 23.0));
}

}  // namespace

int main() {
    TestSelectRefreshRate();
    TestLatencyAccumulator();
    std::printf("test_display_timing: ok\n");
    return 0;
}
