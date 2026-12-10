// AMD AMF による HEVC エンコーダの実機テスト。amfrt64.dll が無い・初期化できない環境（AMD の
// GPU/ドライバがない）では 77 を返して終了する。CTest 側は SKIP_RETURN_CODE 77 で SKIP 扱いにする
// （pc/tests/CMakeLists.txt）
#undef NDEBUG

#ifdef _WIN32
// windows.h の min/max マクロが std::min/std::max とぶつかるので止める
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <d3d11.h>

#include <winrt/base.h>
#endif

#include <cassert>
#include <cstdio>
#include <cstdlib>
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

// フェーズ5（GPU 内で完結するエンコード）の疎通確認。CaptureSource が動画モードで行うのと同じ経路
// （自前の D3D11 デバイス上に BGRA テクスチャを置き、その同じデバイスで初期化した VideoEncoder に
// CPU を経由せず渡す）を、自前のテクスチャで再現する。amfrt64.dll が無い環境はここに来る前に
// main() が既に 77 で抜けている
#ifdef _WIN32
void RunGpuTextureTest() {
    constexpr int kGpuFrameCount = 30;

    winrt::com_ptr<ID3D11Device> device;
    winrt::com_ptr<ID3D11DeviceContext> context;
    const HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                         D3D11_SDK_VERSION, device.put(), nullptr, context.put());
    if (FAILED(hr)) {
        std::fprintf(stderr,
                    "test_video_encoder: D3D11CreateDevice failed for the GPU texture test: "
                    "0x%08x\n",
                    static_cast<uint32_t>(hr));
        std::exit(1);
    }

    VideoEncoder gpuEncoder;
    std::string gpuError;
    const GpuDeviceHandle deviceHandle{GpuBackend::kD3D11, device.get()};
    if (!gpuEncoder.Init(kWidth, kHeight, kFps, kBitrateMbps, &gpuError, deviceHandle)) {
        // 同じ環境で CPU 版の Init は main() で既に成功しているので、ここでの失敗は
        // GPU テクスチャ経路固有の問題。SKIP ではなく失敗にする
        std::fprintf(stderr, "test_video_encoder: GPU texture Init failed: %s\n", gpuError.c_str());
        std::exit(1);
    }

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(kWidth);
    desc.Height = static_cast<UINT>(kHeight);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    winrt::com_ptr<ID3D11Texture2D> gpuTexture;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, gpuTexture.put()))) {
        std::fprintf(stderr, "test_video_encoder: CreateTexture2D(gpuTexture) failed\n");
        std::exit(1);
    }

    // CaptureSource と同じく、CPU からは staging テクスチャに書いてから GPU 上で
    // CopyResource するだけにする（CPU からエンコーダ用テクスチャへ直接書き込む経路は使わない）
    D3D11_TEXTURE2D_DESC stagingDesc = desc;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.BindFlags = 0;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    winrt::com_ptr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&stagingDesc, nullptr, staging.put()))) {
        std::fprintf(stderr, "test_video_encoder: CreateTexture2D(staging) failed\n");
        std::exit(1);
    }

    std::vector<uint8_t> frame(static_cast<size_t>(kWidth) * kHeight * 4);
    double totalMs = 0.0;
    for (int i = 0; i < kGpuFrameCount; ++i) {
        FillGradientFrame(&frame, i);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(staging.get(), 0, D3D11_MAP_WRITE, 0, &mapped))) {
            std::fprintf(stderr, "test_video_encoder: Map(staging) failed at frame %d\n", i);
            std::exit(1);
        }
        const size_t rowBytes = static_cast<size_t>(kWidth) * 4;
        const uint8_t* src = frame.data();
        uint8_t* dst = static_cast<uint8_t*>(mapped.pData);
        for (int y = 0; y < kHeight; ++y) {
            std::memcpy(dst, src, rowBytes);
            src += rowBytes;
            dst += mapped.RowPitch;
        }
        context->Unmap(staging.get(), 0);
        context->CopyResource(gpuTexture.get(), staging.get());

        std::vector<uint8_t> out;
        bool isIdr = false;
        std::string error;
        const bool forceIdr = (i == 0);
        const GpuFrameHandle frameHandle{GpuBackend::kD3D11, gpuTexture.get()};
        const bool ok = gpuEncoder.EncodeGpuFrame(frameHandle, forceIdr, &out, &isIdr, &error);
        if (!ok) {
            std::fprintf(stderr, "test_video_encoder: EncodeTexture failed at frame %d: %s\n", i,
                        error.c_str());
            std::exit(1);
        }
        assert(!out.empty());

        std::vector<NalUnit> units;
        assert(SplitAnnexBNalUnits(out.data(), out.size(), &units));
        assert(ContainsHevcIdr(units) == isIdr);
        if (i == 0) {
            assert(isIdr);
        }
        totalMs += gpuEncoder.LastEncodeMs();
    }

    std::printf("test_video_encoder: gpu texture path ok (frames=%d avg_encode=%.3fms)\n",
               kGpuFrameCount, totalMs / kGpuFrameCount);
    std::fflush(stdout);
}
#endif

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

    // 境界条件テスト:
    // (a) 低 fps (--synthetic 既定 10fps / 50Mbps) で VBV 上限超過を起こさず初期化＆エンコードできる
    // (b) 高ビットレート (250Mbps) で peak < target の矛盾を起こさない
    // (c) 同一静止フレームの連続リファイン（3 回連続再エンコード）が通る
    {
        VideoEncoder lowFpsEnc;
        std::string err;
        assert(lowFpsEnc.Init(kWidth, kHeight, 10, 50, &err));
        std::vector<uint8_t> out;
        bool isIdr = false;
        assert(lowFpsEnc.Encode(frame.data(), static_cast<size_t>(kWidth) * 4, true, &out, &isIdr,
                                &err));
        assert(isIdr && !out.empty());
        for (int r = 0; r < 3; ++r) {
            assert(lowFpsEnc.Encode(frame.data(), static_cast<size_t>(kWidth) * 4, false, &out,
                                    &isIdr, &err));
            assert(!isIdr && !out.empty());
        }
    }
    {
        VideoEncoder highBrEnc;
        std::string err;
        assert(highBrEnc.Init(kWidth, kHeight, 60, 250, &err));
        std::vector<uint8_t> out;
        bool isIdr = false;
        assert(highBrEnc.Encode(frame.data(), static_cast<size_t>(kWidth) * 4, true, &out, &isIdr,
                                &err));
        assert(isIdr && !out.empty());
    }
    {
        // 低ビットレート (10Mbps) で MAX_QP 緩和が効いて安定動作すること
        VideoEncoder lowBrEnc;
        std::string err;
        assert(lowBrEnc.Init(kWidth, kHeight, 60, 10, &err));
        std::vector<uint8_t> out;
        bool isIdr = false;
        assert(lowBrEnc.Encode(frame.data(), static_cast<size_t>(kWidth) * 4, true, &out, &isIdr,
                                &err));
        assert(isIdr && !out.empty());
        assert(lowBrEnc.Encode(frame.data(), static_cast<size_t>(kWidth) * 4, false, &out, &isIdr,
                               &err));
        assert(!isIdr && !out.empty());
    }

#ifdef _WIN32
    // フェーズ5: GPU テクスチャを直接渡す経路（CaptureSource が動画モードで使うのと同じ経路）
    RunGpuTextureTest();
#endif

    std::printf("test_video_encoder: ok\n");
    return 0;
}
