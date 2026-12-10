// Quest 3S 音声リングバッファ（AudioRingBuffer）のホスト単体テスト
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <vector>

#include "audio_ring.h"

int main() {
    AudioRingBuffer ring(1024);
    assert(ring.AvailableSamples() == 0);

    std::vector<int16_t> in(480, 0);
    for (size_t i = 0; i < in.size(); ++i) {
        in[i] = static_cast<int16_t>(i * 10);
    }
    ring.Push(in.data(), in.size());
    assert(ring.AvailableSamples() == 480);

    std::vector<int16_t> out(240, -1);
    assert(ring.Pop(out.data(), out.size(), 1.0f) == 240);
    for (size_t i = 0; i < out.size(); ++i) {
        assert(out[i] == static_cast<int16_t>(i * 10));
    }

    // ミュート（gain=0）で無音出力
    assert(ring.Pop(out.data(), out.size(), 0.0f) == 240);
    for (int16_t s : out) {
        assert(s == 0);
    }

    // アンダーラン時はゼロ埋め
    std::vector<int16_t> under(64, 1234);
    assert(ring.Pop(under.data(), under.size(), 1.0f) == 0);
    for (int16_t s : under) {
        assert(s == 0);
    }

    // オーバーフローでもクラッシュせずステレオ境界（偶数）を保つ
    std::vector<int16_t> big(2048, 500);
    ring.Push(big.data(), big.size());
    assert(ring.AvailableSamples() <= ring.CapacitySamples());
    assert((ring.AvailableSamples() % 2) == 0);

    std::printf("test_audio_ring: ok\n");
    return 0;
}
