// AMD AMF による HEVC エンコーダの実機テスト。amfrt64.dll が無い・初期化できない環境（AMD の
// GPU/ドライバがない）では 77 を返して終了する。CTest 側は SKIP_RETURN_CODE 77 で SKIP 扱いにする
// （pc/tests/CMakeLists.txt）
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "annexb.h"
#include "video_encoder.h"

using namespace qvdp;

namespace {

constexpr int kWidth = 1920;
constexpr int kHeight = 1080;
constexpr int kFps = 60;
constexpr int kBitrateMbps = 50;
constexpr int kFrameCount = 120;
constexpr int kForceIdrFrameIndex = 59;  // 60 枚目（0 始まり）
constexpr double kMaxAverageEncodeMs = 5.0;

// HEVC の VCL（スライス）NAL は nal_unit_type < 32。1 アクセスユニットに 1 スライスのはず
// （AMF_VIDEO_ENCODER_HEVC_SLICES_PER_FRAME の既定値は 1）
size_t CountVclNalUnits(const std::vector<NalUnit>& units) {
    size_t count = 0;
    for (const NalUnit& unit : units) {
        const int type = unit.HevcNalType();
        if (type >= 0 && type < 32) {
            ++count;
        }
    }
    return count;
}

// frame_source.h の kFull 合成パターンと同じ発想（全画面が毎フレーム変わる斜めグラデーション）。
// vellum_core の frame_source.cpp は WGC キャプチャのために別実行体に組み込まれているだけなので、
// AMF 依存の video_encoder からは引かず、テストに必要な最小限をここで作る
void FillGradientFrame(std::vector<uint8_t>* frame, int frameIndex) {
    for (int y = 0; y < kHeight; ++y) {
        uint8_t* row = frame->data() + static_cast<size_t>(y) * kWidth * 4;
        for (int x = 0; x < kWidth; ++x) {
            row[0] = static_cast<uint8_t>(x - y);                    // B
            row[1] = static_cast<uint8_t>(y * 2 - frameIndex);       // G
            row[2] = static_cast<uint8_t>(x + y + frameIndex * 3);   // R
            row[3] = 0xff;                                          // A
            row += 4;
        }
    }
}

}  // namespace

int main() {
    VideoEncoder encoder;
    std::string error;
    if (!encoder.Init(kWidth, kHeight, kFps, kBitrateMbps, &error)) {
        std::printf("test_video_encoder: SKIP (%s)\n", error.c_str());
        return 77;
    }
    std::printf("test_video_encoder: usage=%s converter=%s\n", encoder.UsageName().c_str(),
               encoder.UsedVideoConverter() ? "yes (BGRA -> NV12)" : "no (direct BGRA)");
    std::fflush(stdout);

    // 全画面が毎フレーム変わる合成フレーム（BGRA8）
    std::vector<uint8_t> frame(static_cast<size_t>(kWidth) * kHeight * 4);

    double totalMs = 0.0;
    double maxMs = 0.0;
    size_t idrBytesTotal = 0;
    size_t idrCount = 0;
    size_t pBytesTotal = 0;
    size_t pCount = 0;

    for (int i = 0; i < kFrameCount; ++i) {
        FillGradientFrame(&frame, i);
        // IDR 周期は無限（AMF_VIDEO_ENCODER_HEVC_NUM_GOPS_PER_IDR=0）なので、ストリーム開始時の
        // VPS/SPS/PPS 付き IDR も含めて、呼び出し側が明示的に forceIdr で要求する必要がある
        const bool forceIdr = (i == 0 || i == kForceIdrFrameIndex);

        std::vector<uint8_t> out;
        bool isIdr = false;
        const bool ok = encoder.Encode(frame.data(), static_cast<size_t>(kWidth) * 4, forceIdr,
                                       &out, &isIdr, &error);
        if (!ok) {
            std::fprintf(stderr, "test_video_encoder: Encode failed at frame %d: %s\n", i,
                        error.c_str());
            return 1;
        }
        assert(!out.empty());  // (1) 1 入力に対して 1 アクセスユニット

        std::vector<NalUnit> units;
        const bool split = SplitAnnexBNalUnits(out.data(), out.size(), &units);
        assert(split);
        assert(CountVclNalUnits(units) == 1);

        const bool hasIdrNal = ContainsHevcIdr(units);
        const bool hasParamSet = ContainsHevcParameterSet(units);
        assert(hasIdrNal == isIdr);  // Encode() の isIdr と Annex-B の内容が一致する

        if (forceIdr) {
            // (2) 最初のフレームは VPS/SPS/PPS 付きの IDR。
            // (3) forceIdr のフレームも同様（HEADER_INSERTION_MODE=IDR_ALIGNED）
            assert(hasIdrNal);
            assert(hasParamSet);
        } else {
            // (3) それ以外は非 IDR
            assert(!hasIdrNal);
        }

        if (isIdr) {
            idrBytesTotal += out.size();
            ++idrCount;
        } else {
            pBytesTotal += out.size();
            ++pCount;
        }

        const double ms = encoder.LastEncodeMs();
        totalMs += ms;
        if (ms > maxMs) {
            maxMs = ms;
        }
    }

    const double averageMs = totalMs / kFrameCount;
    std::printf("test_video_encoder: frames=%d avg_encode=%.3fms max_encode=%.3fms\n", kFrameCount,
               averageMs, maxMs);
    std::printf("test_video_encoder: idr avg_bytes=%.0f (n=%zu) p avg_bytes=%.0f (n=%zu)\n",
               idrCount > 0 ? static_cast<double>(idrBytesTotal) / static_cast<double>(idrCount)
                            : 0.0,
               idrCount,
               pCount > 0 ? static_cast<double>(pBytesTotal) / static_cast<double>(pCount) : 0.0,
               pCount);
    std::fflush(stdout);

    assert(idrCount == 2);  // 1 枚目 + forceIdr の 1 回
    assert(pCount == static_cast<size_t>(kFrameCount) - 2);
    // (4) 平均エンコード時間は 5ms 以下（RX 7800 XT での実測を想定）
    assert(averageMs <= kMaxAverageEncodeMs);

    std::printf("test_video_encoder: ok\n");
    return 0;
}
