#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

#include "audio_ring.h"

struct AAudioStreamStruct;

// Quest 3S 向け低遅延 AAudio 再生器（フェーズ 10）。
// 受信スレッドから PushPcm() で 48kHz ステレオ PCM16LE を投入し、AAudio の低遅延コールバックが
// ロックフリーの AudioRingBuffer から読み出して再生する。
// ヘッドホン抜き差し等による AAUDIO_ERROR_DISCONNECTED は ErrorCallback で検知し、
// メインスレッドの PollRestart() で安全に再オープンする。

class AudioPlayer {
public:
    AudioPlayer() = default;
    ~AudioPlayer();
    AudioPlayer(const AudioPlayer&) = delete;
    AudioPlayer& operator=(const AudioPlayer&) = delete;

    // 48kHz ステレオ PCM16 の低遅延ストリームを開く。失敗しても致命的にはせず false を返す
    bool Init();
    void Shutdown();

    // メインスレッドから定期的に呼ぶ。AAudio 切断エラーが発生していれば安全に再オープンする
    void PollRestart();

    // 受信スレッドから呼ぶ。sampleRate == 48000、channels == 1 or 2 の PCM16LE を受け付ける
    void PushPcm(uint32_t sampleRate, uint8_t channels, const uint8_t* pcmBytes, size_t pcmLen);

    void SetMuted(bool muted) { muted_.store(muted, std::memory_order_relaxed); }
    bool Muted() const { return muted_.load(std::memory_order_relaxed); }
    void SetVolume(float volume);

    // AAudio コールバック用（内部）
    int OnAudioData(void* audioData, int32_t numFrames);
    void OnAudioError(int error);

private:
    AAudioStreamStruct* stream_ = nullptr;
    AudioRingBuffer ring_{48000 * 2 * 80 / 1000};  // 最大 80ms（コンシューマ側で 26〜60ms 内に自動制御）
    std::atomic<bool> muted_{false};
    std::atomic<float> volume_{1.0f};
    std::atomic<bool> running_{false};
    std::atomic<bool> needsRestart_{false};
    std::mutex lifecycleMutex_;
};
