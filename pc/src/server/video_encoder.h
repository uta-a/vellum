#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "gpu_surface.h"

// ハードウェア HEVC 低遅延エンコーダ。
// - Windows: AMD AMF（platform/win/video_encoder_amf.cpp、amfrt64.dll を実行時ロード）
// - macOS:   VideoToolbox（platform/mac/video_encoder_vt.mm、予定）
// - 入力は CPU 上の BGRA8（width*height*4、行ピッチ stride）か、Init() に渡した共有デバイス上の
//   GPU サーフェス（EncodeGpuFrame）。
// - 低遅延（1 入力 1 出力）: Encode()/EncodeGpuFrame() が返るまでに 1 アクセスユニット分の
//   HEVC Annex-B バイト列を取り出す。

namespace qvdp {

class VideoEncoder {
public:
    VideoEncoder();
    ~VideoEncoder();
    VideoEncoder(const VideoEncoder&) = delete;
    VideoEncoder& operator=(const VideoEncoder&) = delete;

    // amfrt64.dll の読み込みと HEVC エンコーダの初期化まで行う。
    // sharedDevice が nullptr（既定）なら自前の DX11 デバイスと AMF コンテキストを作り、Encode()
    // で CPU の BGRA を渡す。sharedDevice を渡すと、そのデバイスで AMF コンテキストを初期化し
    // （InitDX11）、自前のデバイスは作らない。呼び出し側はそのデバイス上のテクスチャを
    // EncodeTexture() でそのまま渡せる（CPU への読み戻しなし）。sharedDevice の所有権は呼び出し側
    // のまま（このクラスは参照カウントだけ足す）で、破棄する・作り直すときは呼び出し側がこの
    // VideoEncoder も作り直すこと
    // USAGE は ULTRA_LOW_LATENCY を試し、失敗したら LOW_LATENCY にフォールバックする（UsageName() で分かる）。
    // エンコーダが BGRA を直接受けられなければ VideoConverter 経由に切り替える（UsedVideoConverter() で分かる）。
    // amfrt64.dll がない・初期化に失敗した環境では false を返す（呼び出し側は SKIP 扱いにしてよい）
    bool Init(int width, int height, int fps, int bitrateMbps, std::string* error,
              GpuDeviceHandle sharedDevice = {});

    // bgra は width*height の BGRA8（1 行 stride バイト、stride >= width*4）。
    // forceIdr なら VPS/SPS/PPS 付きの IDR を強制する。1 回の呼び出しで 1 アクセスユニットを
    // Annex-B（スタートコード付き）で out に入れて返す。isIdr には annexb.h で判定した結果を入れる
    bool Encode(const uint8_t* bgra, size_t stride, bool forceIdr, std::vector<uint8_t>* out,
                bool* isIdr, std::string* error);

    // frame は Init(..., sharedDevice) と同じバックエンド上の GPU サーフェス（Win: ID3D11Texture2D*、
    // Mac: CVPixelBufferRef、BGRA8）。CPU に読み戻さずそのままエンコードする。
    // forceIdr/out/isIdr/error の意味は Encode() と同じ
    bool EncodeGpuFrame(GpuFrameHandle frame, bool forceIdr, std::vector<uint8_t>* out,
                        bool* isIdr, std::string* error);

    // 直前の Encode() で SubmitInput から出力を取り出すまでにかかった時間（ミリ秒）
    double LastEncodeMs() const;

    // エンコーダが BGRA を直接受けられず、VideoConverter で NV12 に変換してから渡したか
    bool UsedVideoConverter() const;

    // 実際に使われた USAGE（"ultra_low_latency" か "low_latency"）。Init 前は空文字列
    const std::string& UsageName() const;

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

}  // namespace qvdp
