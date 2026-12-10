#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

// システム音声ループバックキャプチャ（フェーズ 10）。
// 出力は常に 48kHz ステレオ PCM 16bit little-endian（10ms = 480 フレーム = 1920 バイト単位）。
// Windows 実装は platform/win/audio_source_wasapi.cpp（WASAPI ループバック）、
// macOS 実装は platform/mac/audio_source_mac.mm（ScreenCaptureKit / CoreAudio）。

namespace qvdp {

constexpr uint32_t kAudioSampleRate = 48000;
constexpr uint8_t kAudioChannels = 2;

class AudioSource {
public:
    // 48kHz ステレオ PCM16LE チャンクが届くたびに専用キャプチャスレッドから呼ばれる
    using ChunkCallback =
        std::function<void(uint32_t sampleRate, uint8_t channels, const uint8_t* pcm, size_t len)>;

    virtual ~AudioSource() = default;
    // キャプチャスレッドを確実に停止して join する（コールバックが二度と呼ばれないことを保証）
    virtual void Stop() = 0;
};

// システムの既定再生デバイスからループバックキャプチャを開始する。失敗時は nullptr を返し *error に理由を入れる
std::unique_ptr<AudioSource> OpenAudioLoopback(AudioSource::ChunkCallback callback,
                                               std::string* error);

}  // namespace qvdp
