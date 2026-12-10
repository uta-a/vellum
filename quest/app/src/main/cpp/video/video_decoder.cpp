#include "video_decoder.h"

// gl2ext.h は GLenum 等の型を GLES3/gl3.h（もしくは GLES2/gl2.h）に依存するので先に include する
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <android/native_window_jni.h>
#include <android/surface_texture_jni.h>
#include <media/NdkMediaFormat.h>

#include <chrono>
#include <cstdio>
#include <cstring>

#include "log.h"

namespace {

constexpr char kMimeHevc[] = "video/hevc";

int64_t NowMicros() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// JNI 呼び出し直後の例外を拾って error に詰める。例外が無ければ false
bool TakeException(JNIEnv* env, const char* what, std::string* error) {
    if (!env->ExceptionCheck()) {
        return false;
    }
    env->ExceptionDescribe();
    env->ExceptionClear();
    if (error != nullptr) {
        *error = std::string(what) + " threw a Java exception";
    }
    return true;
}

void SetError(const std::string& message, std::string* error) {
    LOGE("video_decoder: %s", message.c_str());
    if (error != nullptr) {
        *error = message;
    }
}

}  // namespace

VideoDecoder::~VideoDecoder() {
    Shutdown();
}

bool VideoDecoder::Init(JNIEnv* env, int width, int height, const std::string& decoderName,
                        std::string* error) {
    if (error != nullptr) {
        error->clear();
    }
    if (initialized_) {
        SetError("VideoDecoder::Init called while already initialized", error);
        return false;
    }
    if (env == nullptr || width <= 0 || height <= 0) {
        SetError("VideoDecoder::Init: invalid arguments", error);
        return false;
    }

    env_ = env;
    width_ = width;
    height_ = height;
    decoderName_ = decoderName;

    // GL_TEXTURE_EXTERNAL_OES のテクスチャを 1 枚用意する。
    // SurfaceTexture(int texName) はこの呼び出しスレッドにカレントな GL コンテキストへ
    // 直ちにテクスチャを結び付けるので、EGL コンテキストがカレントなスレッドで呼ぶこと
    glGenTextures(1, &oesTexture_);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, oesTexture_);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);

    // env->FindClass 等は失敗すると例外を積んで nullptr を返す。ここで積んだ例外を残すと
    // 以降の JNI 呼び出しがすべて失敗するので、nullptr かどうかに関わらず必ず例外を先に処理する

    jclass surfaceTextureClass = env->FindClass("android/graphics/SurfaceTexture");
    const bool threw1 = TakeException(env, "FindClass(SurfaceTexture)", error);
    if (threw1 || surfaceTextureClass == nullptr) {
        if (!threw1) {
            SetError("android.graphics.SurfaceTexture class not found", error);
        }
        Shutdown();
        return false;
    }
    jmethodID surfaceTextureCtor = env->GetMethodID(surfaceTextureClass, "<init>", "(I)V");
    const bool threw2 = TakeException(env, "GetMethodID(SurfaceTexture.<init>)", error);
    if (threw2 || surfaceTextureCtor == nullptr) {
        if (!threw2) {
            SetError("SurfaceTexture(int) constructor not found", error);
        }
        env->DeleteLocalRef(surfaceTextureClass);
        Shutdown();
        return false;
    }
    jobject localSurfaceTexture =
        env->NewObject(surfaceTextureClass, surfaceTextureCtor, static_cast<jint>(oesTexture_));
    // NewObject が終わるまで jclass を消さない（先に消すと CheckJNI で abort する）
    env->DeleteLocalRef(surfaceTextureClass);
    const bool threw3 = TakeException(env, "new SurfaceTexture(int)", error);
    if (threw3 || localSurfaceTexture == nullptr) {
        if (!threw3) {
            SetError("failed to create SurfaceTexture", error);
        }
        Shutdown();
        return false;
    }

    jclass surfaceClass = env->FindClass("android/view/Surface");
    const bool threw4 = TakeException(env, "FindClass(Surface)", error);
    if (threw4 || surfaceClass == nullptr) {
        if (!threw4) {
            SetError("android.view.Surface class not found", error);
        }
        env->DeleteLocalRef(localSurfaceTexture);
        Shutdown();
        return false;
    }
    jmethodID surfaceCtor = env->GetMethodID(surfaceClass, "<init>", "(Landroid/graphics/SurfaceTexture;)V");
    const bool threw5 = TakeException(env, "GetMethodID(Surface.<init>)", error);
    if (threw5 || surfaceCtor == nullptr) {
        if (!threw5) {
            SetError("Surface(SurfaceTexture) constructor not found", error);
        }
        env->DeleteLocalRef(surfaceClass);
        env->DeleteLocalRef(localSurfaceTexture);
        Shutdown();
        return false;
    }
    jobject localSurface = env->NewObject(surfaceClass, surfaceCtor, localSurfaceTexture);
    const bool threw6 = TakeException(env, "new Surface(SurfaceTexture)", error);
    env->DeleteLocalRef(surfaceClass);
    if (threw6 || localSurface == nullptr) {
        if (!threw6) {
            SetError("failed to create Surface", error);
        }
        env->DeleteLocalRef(localSurfaceTexture);
        Shutdown();
        return false;
    }

    window_ = ANativeWindow_fromSurface(env, localSurface);
    env->DeleteLocalRef(localSurface);
    if (window_ == nullptr) {
        SetError("ANativeWindow_fromSurface failed", error);
        env->DeleteLocalRef(localSurfaceTexture);
        Shutdown();
        return false;
    }

    surfaceTexture_ = ASurfaceTexture_fromSurfaceTexture(env, localSurfaceTexture);
    if (surfaceTexture_ == nullptr) {
        SetError("ASurfaceTexture_fromSurfaceTexture failed", error);
        env->DeleteLocalRef(localSurfaceTexture);
        Shutdown();
        return false;
    }

    // ASurfaceTexture_fromSurfaceTexture の戻り値が有効な間は Java 側の SurfaceTexture を
    // 生かしておく必要があるため、グローバル参照として保持する
    surfaceTextureRef_ = env->NewGlobalRef(localSurfaceTexture);
    env->DeleteLocalRef(localSurfaceTexture);
    if (surfaceTextureRef_ == nullptr) {
        SetError("NewGlobalRef(SurfaceTexture) failed", error);
        Shutdown();
        return false;
    }

    bool codecCreated = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        codecCreated = CreateCodecLocked(error);
    }
    // Shutdown() も mutex_ を取るので、上のロックを外した後に呼ぶ（デッドロック回避）
    if (!codecCreated) {
        Shutdown();
        return false;
    }

    initialized_ = true;
    return true;
}

void VideoDecoder::Shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    DestroyCodecLocked();

    if (surfaceTexture_ != nullptr) {
        ASurfaceTexture_release(surfaceTexture_);
        surfaceTexture_ = nullptr;
    }
    if (window_ != nullptr) {
        ANativeWindow_release(window_);
        window_ = nullptr;
    }
    if (env_ != nullptr && surfaceTextureRef_ != nullptr) {
        env_->DeleteGlobalRef(surfaceTextureRef_);
    }
    surfaceTextureRef_ = nullptr;
    if (oesTexture_ != 0) {
        glDeleteTextures(1, &oesTexture_);
        oesTexture_ = 0;
    }
    env_ = nullptr;
    initialized_ = false;
}

bool VideoDecoder::CreateCodecLocked(std::string* error) {
    AMediaCodec* codec = decoderName_.empty() ? AMediaCodec_createDecoderByType(kMimeHevc)
                                              : AMediaCodec_createCodecByName(decoderName_.c_str());
    if (codec == nullptr) {
        SetError(decoderName_.empty() ? "AMediaCodec_createDecoderByType(video/hevc) failed"
                                      : ("AMediaCodec_createCodecByName failed: " + decoderName_),
                error);
        return false;
    }

    AMediaFormat* format = AMediaFormat_new();
    AMediaFormat_setString(format, AMEDIAFORMAT_KEY_MIME, kMimeHevc);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_WIDTH, width_);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_HEIGHT, height_);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_LOW_LATENCY, 1);

    const media_status_t configureStatus = AMediaCodec_configure(codec, format, window_, nullptr, 0);
    AMediaFormat_delete(format);
    if (configureStatus != AMEDIA_OK) {
        char message[96];
        snprintf(message, sizeof(message), "AMediaCodec_configure failed: %d", static_cast<int>(configureStatus));
        SetError(message, error);
        AMediaCodec_delete(codec);
        return false;
    }

    const media_status_t startStatus = AMediaCodec_start(codec);
    if (startStatus != AMEDIA_OK) {
        char message[64];
        snprintf(message, sizeof(message), "AMediaCodec_start failed: %d", static_cast<int>(startStatus));
        SetError(message, error);
        AMediaCodec_delete(codec);
        return false;
    }

    char* name = nullptr;
    if (AMediaCodec_getName(codec, &name) == AMEDIA_OK && name != nullptr) {
        LOGI("hevc decoder: %s (%dx%d)", name, width_, height_);
        AMediaCodec_releaseName(codec, name);
    } else {
        LOGI("hevc decoder created (name unavailable, %dx%d)", width_, height_);
    }

    codec_ = codec;
    return true;
}

void VideoDecoder::DestroyCodecLocked() {
    if (codec_ != nullptr) {
        AMediaCodec_stop(codec_);
        AMediaCodec_delete(codec_);
        codec_ = nullptr;
    }
}

bool VideoDecoder::QueueAccessUnit(const uint8_t* data, size_t size, int64_t receivedMicros, bool isIdr,
                                   int timeoutUs, std::string* error) {
    if (error != nullptr) {
        error->clear();
    }
    if (data == nullptr && size > 0) {
        SetError("QueueAccessUnit: data is null", error);
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (codec_ == nullptr) {
        SetError("QueueAccessUnit: decoder is not initialized", error);
        return false;
    }

    const ssize_t idx = AMediaCodec_dequeueInputBuffer(codec_, timeoutUs);
    if (idx == AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
        // 入力キューが詰まっている。エラーではなく背圧なので error は空のままにする
        return false;
    }
    if (idx < 0) {
        char message[64];
        snprintf(message, sizeof(message), "AMediaCodec_dequeueInputBuffer failed: %zd", idx);
        SetError(message, error);
        return false;
    }

    size_t capacity = 0;
    uint8_t* buffer = AMediaCodec_getInputBuffer(codec_, static_cast<size_t>(idx), &capacity);
    if (buffer == nullptr) {
        SetError("AMediaCodec_getInputBuffer returned null", error);
        return false;
    }

    // untrusted な入力: 入力バッファの容量を超えるアクセスユニットは受け付けない。
    // dequeue 済みのバッファを取り消す API は無いので、0 バイトで返して捨てる
    if (size > capacity) {
        AMediaCodec_queueInputBuffer(codec_, static_cast<size_t>(idx), 0, 0,
                                     static_cast<uint64_t>(receivedMicros), 0);
        char message[128];
        snprintf(message, sizeof(message), "access unit (%zu bytes) exceeds input buffer capacity (%zu bytes)",
                size, capacity);
        SetError(message, error);
        return false;
    }

    if (size > 0) {
        memcpy(buffer, data, size);
    }
    // KEY_FRAME フラグはデコーダの動作を変えない（IDR かどうかはビットストリームから検出される）が、
    // 呼び出し側の意図をそのまま残しておく
    const uint32_t flags = isIdr ? AMEDIACODEC_BUFFER_FLAG_KEY_FRAME : 0;
    const media_status_t status = AMediaCodec_queueInputBuffer(
        codec_, static_cast<size_t>(idx), 0, size, static_cast<uint64_t>(receivedMicros), flags);
    if (status != AMEDIA_OK) {
        char message[64];
        snprintf(message, sizeof(message), "AMediaCodec_queueInputBuffer failed: %d", static_cast<int>(status));
        SetError(message, error);
        return false;
    }
    return true;
}

bool VideoDecoder::DequeueOutputFrame(int timeoutUs, int64_t* receivedMicros, int64_t* decodeMicros,
                                      std::string* error) {
    if (error != nullptr) {
        error->clear();
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (codec_ == nullptr || surfaceTexture_ == nullptr) {
        SetError("DequeueOutputFrame: decoder is not initialized", error);
        return false;
    }

    AMediaCodecBufferInfo info{};
    const ssize_t idx = AMediaCodec_dequeueOutputBuffer(codec_, &info, timeoutUs);
    if (idx == AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
        return false;  // 新しい出力が無い。エラーではない
    }
    if (idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED || idx == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) {
        // Surface 出力なので、フォーマット変更（解像度変化を含む）は次の updateTexImage に
        // そのまま反映される。ここでは無視して次のフレームを待つ
        return false;
    }
    if (idx < 0) {
        char message[64];
        snprintf(message, sizeof(message), "AMediaCodec_dequeueOutputBuffer failed: %zd", idx);
        SetError(message, error);
        return false;
    }

    const media_status_t releaseStatus = AMediaCodec_releaseOutputBuffer(codec_, static_cast<size_t>(idx), true);
    if (releaseStatus != AMEDIA_OK) {
        char message[64];
        snprintf(message, sizeof(message), "AMediaCodec_releaseOutputBuffer failed: %d",
                static_cast<int>(releaseStatus));
        SetError(message, error);
        return false;
    }

    if (ASurfaceTexture_updateTexImage(surfaceTexture_) != 0) {
        SetError("ASurfaceTexture_updateTexImage failed", error);
        return false;
    }
    ASurfaceTexture_getTransformMatrix(surfaceTexture_, transformMatrix_);

    // presentationTimeUs としてそのまま渡した receivedMicros を、SurfaceTexture が実際に取り込んだ
    // フレームのタイムスタンプ（ナノ秒）から復元する。updateTexImage が取り込むフレームは
    // 直前に render=true で返したバッファと一致するとは限らないため、bufferInfo ではなく
    // ASurfaceTexture 側のタイムスタンプを使う
    const int64_t timestampNs = ASurfaceTexture_getTimestamp(surfaceTexture_);
    const int64_t frameReceivedMicros = timestampNs / 1000;
    if (receivedMicros != nullptr) {
        *receivedMicros = frameReceivedMicros;
    }
    if (decodeMicros != nullptr) {
        *decodeMicros = NowMicros() - frameReceivedMicros;
    }
    return true;
}

void VideoDecoder::GetTransformMatrix(float matrix[16]) const {
    memcpy(matrix, transformMatrix_, sizeof(transformMatrix_));
}

bool VideoDecoder::Reset(std::string* error) {
    if (error != nullptr) {
        error->clear();
    }
    std::lock_guard<std::mutex> lock(mutex_);
    DestroyCodecLocked();
    return CreateCodecLocked(error);
}
