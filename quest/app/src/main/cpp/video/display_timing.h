#pragma once

#include <cstdint>
#include <vector>

// 表示タイミングまわりの計算（リフレッシュレートの選択と、受信から表示までの遅延の集計）。
// GL にも OpenXR にも Android にも依存しないので、ホスト上の単体テスト（tests/）からそのまま呼べる。
// 時刻はすべて CLOCK_MONOTONIC（= steady_clock）のマイクロ秒

// 表示したタイルの遅延。いずれもタイルごとの値の合計と最大。受信はパケットを読み終えた時刻
struct NetLatency {
    uint64_t tiles = 0;
    int64_t endSumMicros = 0;  // 受信から、そのタイルを載せたフレームの xrEndFrame まで
    int64_t endMaxMicros = 0;
    // 受信から predictedDisplayTime まで。XR_KHR_convert_timespec_time が無いと時計を揃えられないので、
    // 数えられたタイルだけを displayTiles に持つ（0 なら出さない）
    uint64_t displayTiles = 0;
    int64_t displaySumMicros = 0;
    int64_t displayMaxMicros = 0;

    // sample を足し込む（合計は足し、最大は大きい方）
    void Merge(const NetLatency& sample);
    // 平均（ms）。数えたタイルが無ければ 0
    double EndAverageMs() const;
    double DisplayAverageMs() const;
};

// 画面に取り込んだがまだ提出を報告していないタイルの受信時刻を溜め、提出後に遅延へ直す。
// 合計は最初のタイルの時刻からの差で持ち、単調クロックの絶対値を足し合わせて桁あふれさせない
class LatencyAccumulator {
public:
    void Add(int64_t receivedMicros);
    // 溜めたタイルについて、受信から endMicros / displayMicros までの遅延を返して空に戻す。
    // hasDisplay が false なら display 側は数えない
    NetLatency Take(int64_t endMicros, bool hasDisplay, int64_t displayMicros);
    void Reset();
    uint64_t tiles() const { return tiles_; }

private:
    uint64_t tiles_ = 0;
    int64_t baseMicros_ = 0;
    int64_t offsetSumMicros_ = 0;
    int64_t oldestMicros_ = 0;
};

// 対応レートの中から要求するレートを選ぶ。requestedHz が 0 以下なら最大、それ以外は ±0.5Hz で
// 一致するもの、無ければ最大。matched には一致したか（0 以下の要求なら true）を返す。
// rates が空なら 0 を返す
float SelectRefreshRate(const std::vector<float>& rates, int requestedHz, bool* matched);
