#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// AMD AMF（third_party/amf、公開ヘッダのみ）による HEVC 低遅延エンコーダ。HEVC 動画モードの下準備。
//
// - amfrt64.dll は実行時に LoadLibraryExW で読み込む（ビルド時にリンクしない。ドライバが
//   入っていない・古い環境でも vellum-server 自体は起動できるようにするため）
// - 入力は CPU 上の BGRA8（width*height*4、行ピッチ stride）。DX11 デバイスに上げてから
//   エンコーダに渡す。エンコーダが BGRA を直接受けなければ AMF の VideoConverter で
//   NV12（BT.709 limited range）に変換する
// - 低遅延（1 入力 1 出力）: Encode() の中で SubmitInput → QueryOutput をループで待ち、
//   呼び出しが返るまでに 1 アクセスユニット分の Annex-B バイト列を取り出す
//
// vellum_core（静的ライブラリ）とは別にしている。AMF ヘッダ・DLL に依存するのはこのクラスだけで、
// テスト（test_video_encoder）以外からリンクする予定は今のところない

namespace qvdp {

class VideoEncoder {
public:
    VideoEncoder();
    ~VideoEncoder();
    VideoEncoder(const VideoEncoder&) = delete;
    VideoEncoder& operator=(const VideoEncoder&) = delete;

    // amfrt64.dll の読み込み、DX11 デバイスと AMF コンテキストの作成、HEVC エンコーダの初期化まで行う。
    // USAGE は ULTRA_LOW_LATENCY を試し、失敗したら LOW_LATENCY にフォールバックする（UsageName() で分かる）。
    // エンコーダが BGRA を直接受けられなければ VideoConverter 経由に切り替える（UsedVideoConverter() で分かる）。
    // amfrt64.dll がない・初期化に失敗した環境では false を返す（呼び出し側は SKIP 扱いにしてよい）
    bool Init(int width, int height, int fps, int bitrateMbps, std::string* error);

    // bgra は width*height の BGRA8（1 行 stride バイト、stride >= width*4）。
    // forceIdr なら VPS/SPS/PPS 付きの IDR を強制する。1 回の呼び出しで 1 アクセスユニットを
    // Annex-B（スタートコード付き）で out に入れて返す。isIdr には annexb.h で判定した結果を入れる
    bool Encode(const uint8_t* bgra, size_t stride, bool forceIdr, std::vector<uint8_t>* out,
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
