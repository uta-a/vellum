#pragma once

#include <jni.h>
#include <android/native_window.h>
#include <android/surface_texture.h>
#include <media/NdkMediaCodec.h>

#include <cstdint>
#include <mutex>
#include <string>

// HEVC (H.265) を AMediaCodec（NDK MediaCodec）でデコードし、GL_TEXTURE_EXTERNAL_OES の
// テクスチャ（android.graphics.SurfaceTexture 経由）に出力するモジュール。
// このファイルはデコードまでを行い、ネットワーク受信や描画（レイヤーへの合成）へはまだ配線しない。
//
// スレッドの前提:
//  - Init / Shutdown / OesTexture / GetTransformMatrix は、EGL コンテキストがカレントな
//    スレッド（このアプリでは android_main = レンダースレッド）から呼ぶこと。
//    SurfaceTexture(int texName) はその場でカレントの GL コンテキストにテクスチャを結び付けるため
//  - QueueAccessUnit は受信スレッドから呼ぶ
//  - DequeueOutputFrame はレンダースレッド（EGL コンテキストがカレント）から呼ぶ
//  - Reset はどちらのスレッドからでも呼べるが、呼び出し中に QueueAccessUnit /
//    DequeueOutputFrame が同時に走ると AMediaCodec 側の状態が壊れるため、呼び出し側で
//    両スレッドを一度止めてから呼ぶこと（このクラスは同時呼び出しの禁止までは保証しない）
//
// 入力（QueueAccessUnit）と出力（DequeueOutputFrame）の境界は mutex_ で守る。
// AMediaCodec 自体は入力用スレッドと出力用スレッドを分けて呼べる設計だが、このクラスは
// mutex_ で直列化する。timeoutUs は短く（数 ms 程度）保ち、片方のスレッドが長時間ブロックして
// もう片方を遅らせないよう呼び出し側で調整すること。
//
// IDR の契約: Init 直後、および Reset の直後は、次に QueueAccessUnit へ渡す
// アクセスユニットが isIdr=true（IDR フレーム）であることを呼び出し側が保証すること。
// そうでない場合、AMediaCodec が破損した出力やエラーを返すことがある。
//
// セキュリティ: data/size はネットワークから来る信頼できない入力として扱う。
// 入力バッファの容量を超えるアクセスユニットは受け付けずエラーを返す。
class VideoDecoder {
public:
    VideoDecoder() = default;
    ~VideoDecoder();

    VideoDecoder(const VideoDecoder&) = delete;
    VideoDecoder& operator=(const VideoDecoder&) = delete;

    // env は呼び出し元スレッドで AttachCurrentThread 済みのものを渡す（main.cpp と同じ流儀）。
    // width/height は config 等から分かっている初期の復号解像度（AMediaFormat の
    // KEY_WIDTH/KEY_HEIGHT に使う）。decoderName が空でなければ AMediaCodec_createCodecByName で
    // その名前のデコーダを使う（debug.vellum.decoder。呼び出し側が ReadParams() で読んで渡す）。
    // 空なら "video/hevc" の既定デコーダ（AMediaCodec_createDecoderByType）を使う
    bool Init(JNIEnv* env, int width, int height, const std::string& decoderName, std::string* error);
    void Shutdown();

    // 受信スレッドから呼ぶ。data/size は HEVC の 1 アクセスユニット（Annex B、start code 付き）。
    // receivedMicros はこのアクセスユニットを受信し終えた時刻（steady_clock のマイクロ秒）で、
    // presentationTimeUs としてそのまま AMediaCodec に渡し、DequeueOutputFrame で取り戻す。
    //
    // 戻り値:
    //  - true: 入力キューに積んだ
    //  - false かつ *error が空: dequeueInputBuffer が timeoutUs 内に空かなかった
    //    （入力キューが詰まっている。エラーではなく背圧なので、呼び出し側はそのまま再試行するか
    //    このアクセスユニットを捨てるかを選べる）
    //  - false かつ *error が非空: デコーダのエラー。呼び出し側は keyframe_req 等の対処をすること
    bool QueueAccessUnit(const uint8_t* data, size_t size, int64_t receivedMicros, bool isIdr, int timeoutUs,
                        std::string* error);

    // レンダースレッド（EGL コンテキストがカレント）から呼ぶ。出力バッファを 1 つ dequeue して
    // releaseOutputBuffer(render=true) し、ASurfaceTexture_updateTexImage で OES テクスチャに
    // 最新フレームを取り込む。
    //
    // 戻り値:
    //  - true: 新しいフレームを取り込んだ。*receivedMicros にそのフレームの QueueAccessUnit 時の
    //    receivedMicros（ASurfaceTexture_getTimestamp から復元した presentationTimeUs）、
    //    *decodeMicros に受信からこの呼び出しまでの経過時間（マイクロ秒、CLOCK_MONOTONIC）を返す
    //  - false かつ *error が空: 新しい出力が無かった（エラーではない）
    //  - false かつ *error が非空: デコーダのエラー
    bool DequeueOutputFrame(int timeoutUs, int64_t* receivedMicros, int64_t* decodeMicros, std::string* error);

    // 直前に DequeueOutputFrame が取り込んだフレームの変換行列
    // （column-major、glUniformMatrix4fv にそのまま渡せる）
    void GetTransformMatrix(float matrix[16]) const;

    // GL_TEXTURE_EXTERNAL_OES にバインドされたテクスチャ名。Init 後は Shutdown まで変わらない
    uint32_t OesTexture() const { return oesTexture_; }

    // デコーダのエラー時に AMediaCodec を作り直す。SurfaceTexture / GL テクスチャは維持するので
    // 呼び出し側の OES テクスチャの扱いは変えなくてよい。以降の最初のアクセスユニットは
    // isIdr=true であること
    bool Reset(std::string* error);

private:
    bool CreateCodecLocked(std::string* error);
    void DestroyCodecLocked();

    std::mutex mutex_;

    // Init で 1 度だけ作り、Shutdown まで維持する（JNI / GL 資源）
    JNIEnv* env_ = nullptr;
    jobject surfaceTextureRef_ = nullptr;  // グローバル参照
    ASurfaceTexture* surfaceTexture_ = nullptr;
    ANativeWindow* window_ = nullptr;
    uint32_t oesTexture_ = 0;

    // Reset で作り直す
    AMediaCodec* codec_ = nullptr;
    int width_ = 0;
    int height_ = 0;
    std::string decoderName_;  // debug.vellum.decoder。空なら既定デコーダ

    // レンダースレッドだけが読み書きする（DequeueOutputFrame で書き、GetTransformMatrix で読む）
    float transformMatrix_[16] = {
        1, 0, 0, 0,
        0, 1, 0, 0,
        0, 0, 1, 0,
        0, 0, 0, 1,
    };

    bool initialized_ = false;
};
