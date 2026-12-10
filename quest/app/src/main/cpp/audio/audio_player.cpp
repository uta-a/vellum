#include "audio_player.h"

#include <aaudio/AAudio.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "log.h"

namespace {

constexpr size_t kChunkSamples = 960;  // 10ms 分のステレオサンプルをスタック上で安全に処理

aaudio_data_callback_result_t AudioDataCallback(AAudioStream* /*stream*/, void* userData,
                                                void* audioData, int32_t numFrames) {
    auto* player = static_cast<AudioPlayer*>(userData);
    return static_cast<aaudio_data_callback_result_t>(player->OnAudioData(audioData, numFrames));
}

void AudioErrorCallback(AAudioStream* /*stream*/, void* userData, aaudio_result_t error) {
    auto* player = static_cast<AudioPlayer*>(userData);
    player->OnAudioError(static_cast<int>(error));
}

int16_t ReadLe16(const uint8_t* p) {
    const uint16_t u = static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
    int16_t s = 0;
    std::memcpy(&s, &u, sizeof(s));
    return s;
}

}  // namespace

AudioPlayer::~AudioPlayer() { Shutdown(); }

bool AudioPlayer::Init() {
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    if (stream_ != nullptr) {
        return true;
    }
    needsRestart_.store(false, std::memory_order_relaxed);

    AAudioStreamBuilder* builder = nullptr;
    if (AAudio_createStreamBuilder(&builder) != AAUDIO_OK || builder == nullptr) {
        LOGW("audio: AAudio_createStreamBuilder failed");
        return false;
    }

    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setSampleRate(builder, 48000);
    AAudioStreamBuilder_setChannelCount(builder, 2);
    AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setUsage(builder, AAUDIO_USAGE_MEDIA);
    AAudioStreamBuilder_setDataCallback(builder, AudioDataCallback, this);
    AAudioStreamBuilder_setErrorCallback(builder, AudioErrorCallback, this);

    AAudioStream* stream = nullptr;
    const aaudio_result_t openRes = AAudioStreamBuilder_openStream(builder, &stream);
    AAudioStreamBuilder_delete(builder);
    if (openRes != AAUDIO_OK || stream == nullptr) {
        LOGW("audio: AAudioStreamBuilder_openStream failed (%d)", openRes);
        return false;
    }

    // 実際に開かれたフォーマット・チャンネル数・サンプルレートを必ず検証する（RT コールバックの OOB 防止）
    const aaudio_format_t actualFormat = AAudioStream_getFormat(stream);
    const int32_t actualChannels = AAudioStream_getChannelCount(stream);
    const int32_t actualRate = AAudioStream_getSampleRate(stream);
    if (actualFormat != AAUDIO_FORMAT_PCM_I16 || actualChannels != 2 || actualRate != 48000) {
        LOGE("audio: unexpected AAudio params format=%d ch=%d rate=%d; disabling",
             static_cast<int>(actualFormat), actualChannels, actualRate);
        AAudioStream_close(stream);
        return false;
    }

    const int32_t burst = AAudioStream_getFramesPerBurst(stream);
    if (burst > 0) {
        AAudioStream_setBufferSizeInFrames(stream, burst * 2);
    }

    ring_.Clear();
    const aaudio_result_t startRes = AAudioStream_requestStart(stream);
    if (startRes != AAUDIO_OK) {
        LOGW("audio: AAudioStream_requestStart failed (%d)", startRes);
        AAudioStream_close(stream);
        return false;
    }

    stream_ = stream;
    running_.store(true, std::memory_order_release);
    LOGI("audio: AAudio started (rate=%d ch=%d burst=%d)", actualRate, actualChannels, burst);
    return true;
}

void AudioPlayer::Shutdown() {
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    running_.store(false, std::memory_order_release);
    needsRestart_.store(false, std::memory_order_relaxed);
    if (stream_ != nullptr) {
        AAudioStream_requestStop(stream_);
        AAudioStream_close(stream_);
        stream_ = nullptr;
    }
}

void AudioPlayer::PollRestart() {
    if (!needsRestart_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    LOGI("audio: restarting AAudio stream after disconnect");
    Shutdown();
    Init();
}

void AudioPlayer::SetVolume(float volume) {
    if (!std::isfinite(volume)) {
        volume = 0.0f;
    }
    volume_.store(std::clamp(volume, 0.0f, 1.0f), std::memory_order_relaxed);
}

void AudioPlayer::PushPcm(uint32_t sampleRate, uint8_t channels, const uint8_t* pcmBytes,
                          size_t pcmLen) {
    if (!running_.load(std::memory_order_acquire) || pcmBytes == nullptr || pcmLen == 0) {
        return;
    }
    if (sampleRate != 48000 || (channels != 1 && channels != 2)) {
        return;
    }
    const size_t frameBytes = static_cast<size_t>(channels) * 2;
    const size_t totalFrames = pcmLen / frameBytes;
    if (totalFrames == 0) {
        return;
    }

    // ヒープ確保・アライメント UB を避け、固定スタックバッファへ LE デコードしながら投入する
    int16_t stereoChunk[kChunkSamples];
    size_t frameOffset = 0;
    while (frameOffset < totalFrames) {
        const size_t batchFrames = std::min<size_t>(totalFrames - frameOffset, kChunkSamples / 2);
        for (size_t i = 0; i < batchFrames; ++i) {
            const uint8_t* src = pcmBytes + (frameOffset + i) * frameBytes;
            const int16_t l = ReadLe16(src);
            const int16_t r = (channels == 2) ? ReadLe16(src + 2) : l;
            stereoChunk[i * 2 + 0] = l;
            stereoChunk[i * 2 + 1] = r;
        }
        ring_.Push(stereoChunk, batchFrames * 2);
        frameOffset += batchFrames;
    }
}

int AudioPlayer::OnAudioData(void* audioData, int32_t numFrames) {
    if (audioData == nullptr || numFrames <= 0) {
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }
    const float gain = muted_.load(std::memory_order_relaxed)
                           ? 0.0f
                           : volume_.load(std::memory_order_relaxed);
    ring_.Pop(static_cast<int16_t*>(audioData), static_cast<size_t>(numFrames) * 2, gain,
              /*enablePriming=*/true);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void AudioPlayer::OnAudioError(int error) {
    LOGW("audio: AAudio error callback (%d); scheduling restart", error);
    running_.store(false, std::memory_order_release);
    needsRestart_.store(true, std::memory_order_release);
}
