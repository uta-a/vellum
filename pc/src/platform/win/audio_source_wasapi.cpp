#include "audio_source.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace qvdp {
namespace {

constexpr size_t kChunkFrames = 480;  // 48kHz で 10ms

int16_t FloatToInt16(float sample) {
    if (!std::isfinite(sample)) {
        return 0;
    }
    const float clamped = std::clamp(sample, -1.0f, 1.0f);
    return static_cast<int16_t>(std::lround(clamped * 32767.0f));
}

bool IsAllZero(const int16_t* samples, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        if (samples[i] != 0) {
            return false;
        }
    }
    return true;
}

class WasapiLoopbackSource final : public AudioSource {
public:
    explicit WasapiLoopbackSource(ChunkCallback cb) : callback_(std::move(cb)) {}

    ~WasapiLoopbackSource() override { Stop(); }

    bool Start(std::string* error) {
        stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (stopEvent_ == nullptr) {
            if (error != nullptr) *error = "CreateEventW failed";
            return false;
        }

        thread_ = std::thread([this] { ThreadMain(); });

        bool ok = false;
        std::string err;
        {
            std::unique_lock<std::mutex> lock(initMutex_);
            const bool done =
                initCv_.wait_for(lock, std::chrono::seconds(3), [this] { return initDone_; });
            if (!done) {
                err = "WASAPI loopback init timed out";
            } else {
                ok = initOk_;
                err = initError_;
            }
        }
        if (!ok) {
            Stop();
            if (error != nullptr) {
                *error = err.empty() ? "WASAPI loopback init failed" : err;
            }
            return false;
        }
        return true;
    }

    void Stop() override {
        stopRequested_.store(true);
        if (stopEvent_ != nullptr) {
            SetEvent(stopEvent_);
        }
        if (thread_.joinable()) {
            thread_.join();
        }
        if (stopEvent_ != nullptr) {
            CloseHandle(stopEvent_);
            stopEvent_ = nullptr;
        }
    }

private:
    void SignalInitialReady(bool ok, const std::string& err = "") {
        std::lock_guard<std::mutex> lock(initMutex_);
        if (initDone_) {
            return;
        }
        initOk_ = ok;
        initError_ = err;
        initDone_ = true;
        initCv_.notify_all();
    }

    // 既定の再生デバイスを開いてループバックキャプチャを回す。
    // デバイス変更（AUDCLNT_E_DEVICE_INVALIDATED）が起きたら true を返して外側で再接続する
    bool RunOnce(bool initialAttempt) {
        IMMDeviceEnumerator* enumerator = nullptr;
        IMMDevice* device = nullptr;
        IAudioClient* audioClient = nullptr;
        IAudioCaptureClient* captureClient = nullptr;
        WAVEFORMATEX* mixFormat = nullptr;

        auto cleanup = [&] {
            if (audioClient != nullptr) audioClient->Stop();
            if (mixFormat != nullptr) CoTaskMemFree(mixFormat);
            if (captureClient != nullptr) captureClient->Release();
            if (audioClient != nullptr) audioClient->Release();
            if (device != nullptr) device->Release();
            if (enumerator != nullptr) enumerator->Release();
        };

        auto fail = [&](const char* msg) -> bool {
            if (initialAttempt) {
                SignalInitialReady(false, msg);
            }
            cleanup();
            return false;
        };

        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                      __uuidof(IMMDeviceEnumerator),
                                      reinterpret_cast<void**>(&enumerator));
        if (FAILED(hr) || enumerator == nullptr) return fail("CoCreateInstance(MMDeviceEnumerator) failed");

        hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
        if (FAILED(hr) || device == nullptr) return fail("no default audio render device");

        hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                              reinterpret_cast<void**>(&audioClient));
        if (FAILED(hr) || audioClient == nullptr) return fail("IAudioClient activation failed");

        hr = audioClient->GetMixFormat(&mixFormat);
        if (FAILED(hr) || mixFormat == nullptr) return fail("GetMixFormat failed");

        const bool isFloat =
            (mixFormat->wBitsPerSample == 32) &&
            (mixFormat->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
             (mixFormat->wFormatTag == WAVE_FORMAT_EXTENSIBLE && mixFormat->cbSize >= 22 &&
              std::memcmp(&reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(mixFormat)->SubFormat,
                          &KSDATAFORMAT_SUBTYPE_IEEE_FLOAT, sizeof(GUID)) == 0));
        const bool isPcm16 =
            (mixFormat->wBitsPerSample == 16) &&
            (mixFormat->wFormatTag == WAVE_FORMAT_PCM ||
             (mixFormat->wFormatTag == WAVE_FORMAT_EXTENSIBLE && mixFormat->cbSize >= 22 &&
              std::memcmp(&reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(mixFormat)->SubFormat,
                          &KSDATAFORMAT_SUBTYPE_PCM, sizeof(GUID)) == 0));

        if (!isFloat && !isPcm16) return fail("unsupported WASAPI mix format");
        if (mixFormat->nChannels < 1 || mixFormat->nSamplesPerSec < 8000 ||
            mixFormat->nSamplesPerSec > 384000) {
            return fail("invalid WASAPI mix format rate/channels");
        }
        const UINT32 minBlockAlign =
            static_cast<UINT32>(mixFormat->nChannels) * (mixFormat->wBitsPerSample / 8);
        if (mixFormat->nBlockAlign < minBlockAlign) {
            return fail("invalid WASAPI block alignment");
        }

        const REFERENCE_TIME bufferDuration = 40 * 10000;  // 40ms
        hr = audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK,
                                     bufferDuration, 0, mixFormat, nullptr);
        if (FAILED(hr)) return fail("IAudioClient::Initialize(LOOPBACK) failed");

        hr = audioClient->GetService(__uuidof(IAudioCaptureClient),
                                     reinterpret_cast<void**>(&captureClient));
        if (FAILED(hr) || captureClient == nullptr) return fail("IAudioCaptureClient GetService failed");

        hr = audioClient->Start();
        if (FAILED(hr)) return fail("IAudioClient::Start failed");

        const uint32_t srcRate = mixFormat->nSamplesPerSec;
        const uint16_t srcChannels = mixFormat->nChannels;
        const double step = static_cast<double>(srcRate) / static_cast<double>(kAudioSampleRate);

        if (initialAttempt) {
            SignalInitialReady(true);
        }

        std::vector<float> stereoBuf;
        std::vector<int16_t> outPcm;
        outPcm.reserve(kChunkFrames * kAudioChannels * 2);
        double resamplePos = 0.0;
        size_t silentChunks = 0;
        bool deviceInvalidated = false;

        while (!stopRequested_.load()) {
            if (WaitForSingleObject(stopEvent_, 5) == WAIT_OBJECT_0) {
                break;
            }

            UINT32 packetFrames = 0;
            for (;;) {
                if (stopRequested_.load()) break;
                hr = captureClient->GetNextPacketSize(&packetFrames);
                if (FAILED(hr)) {
                    deviceInvalidated = true;
                    break;
                }
                if (packetFrames == 0) {
                    break;
                }

                BYTE* data = nullptr;
                UINT32 numFrames = 0;
                DWORD flags = 0;
                hr = captureClient->GetBuffer(&data, &numFrames, &flags, nullptr, nullptr);
                if (FAILED(hr)) {
                    deviceInvalidated = true;
                    break;
                }

                const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || data == nullptr;
                const size_t base = stereoBuf.size();
                stereoBuf.resize(base + static_cast<size_t>(numFrames) * 2, 0.0f);
                if (!silent) {
                    auto readSample = [&](UINT32 frameIdx, uint16_t ch) -> float {
                        const size_t offset = static_cast<size_t>(frameIdx) * srcChannels + ch;
                        if (isFloat) {
                            const float v = reinterpret_cast<const float*>(data)[offset];
                            return std::isfinite(v) ? v : 0.0f;
                        }
                        return static_cast<float>(reinterpret_cast<const int16_t*>(data)[offset]) /
                               32768.0f;
                    };
                    for (UINT32 i = 0; i < numFrames; ++i) {
                        float l = readSample(i, 0);
                        float r = srcChannels >= 2 ? readSample(i, 1) : l;
                        // 5.1 / 7.1 サラウンド時はセンター (ch2) とリア (ch4/5 等) をステレオへ畳み込む
                        if (srcChannels >= 3) {
                            const float center = readSample(i, 2) * 0.707f;
                            l += center;
                            r += center;
                        }
                        if (srcChannels >= 6) {
                            l += readSample(i, 4) * 0.5f;
                            r += readSample(i, 5) * 0.5f;
                        }
                        if (srcChannels >= 8) {
                            l += readSample(i, 6) * 0.5f;
                            r += readSample(i, 7) * 0.5f;
                        }
                        stereoBuf[base + static_cast<size_t>(i) * 2 + 0] = std::clamp(l, -1.0f, 1.0f);
                        stereoBuf[base + static_cast<size_t>(i) * 2 + 1] = std::clamp(r, -1.0f, 1.0f);
                    }
                }
                captureClient->ReleaseBuffer(numFrames);

                const size_t availFrames = stereoBuf.size() / 2;
                if (srcRate == kAudioSampleRate) {
                    for (size_t i = 0; i < availFrames; ++i) {
                        outPcm.push_back(FloatToInt16(stereoBuf[i * 2 + 0]));
                        outPcm.push_back(FloatToInt16(stereoBuf[i * 2 + 1]));
                    }
                    stereoBuf.clear();
                } else if (availFrames >= 2) {
                    while (resamplePos + 1.0 < static_cast<double>(availFrames)) {
                        const size_t idx0 = static_cast<size_t>(resamplePos);
                        const float frac = static_cast<float>(resamplePos - static_cast<double>(idx0));
                        const float l = stereoBuf[idx0 * 2 + 0] * (1.0f - frac) +
                                        stereoBuf[(idx0 + 1) * 2 + 0] * frac;
                        const float r = stereoBuf[idx0 * 2 + 1] * (1.0f - frac) +
                                        stereoBuf[(idx0 + 1) * 2 + 1] * frac;
                        outPcm.push_back(FloatToInt16(l));
                        outPcm.push_back(FloatToInt16(r));
                        resamplePos += step;
                    }
                    const size_t consumed =
                        std::min(static_cast<size_t>(resamplePos), availFrames);
                    if (consumed > 0) {
                        stereoBuf.erase(stereoBuf.begin(),
                                        stereoBuf.begin() + static_cast<ptrdiff_t>(consumed * 2));
                        resamplePos = std::max(0.0, resamplePos - static_cast<double>(consumed));
                    }
                }

                constexpr size_t kChunkSamples = kChunkFrames * kAudioChannels;
                while (!stopRequested_.load() && outPcm.size() >= kChunkSamples) {
                    const bool chunkSilent = IsAllZero(outPcm.data(), kChunkSamples);
                    if (chunkSilent) {
                        ++silentChunks;
                    } else {
                        silentChunks = 0;
                    }
                    if (!chunkSilent || silentChunks <= 20) {
                        if (callback_) {
                            callback_(kAudioSampleRate, kAudioChannels,
                                      reinterpret_cast<const uint8_t*>(outPcm.data()),
                                      kChunkSamples * sizeof(int16_t));
                        }
                    }
                    outPcm.erase(outPcm.begin(),
                                 outPcm.begin() + static_cast<ptrdiff_t>(kChunkSamples));
                }
            }
            if (deviceInvalidated) {
                break;
            }
        }

        cleanup();
        return deviceInvalidated && !stopRequested_.load();
    }

    void ThreadMain() {
        const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool comInited = SUCCEEDED(comHr);

        bool initial = true;
        while (!stopRequested_.load()) {
            const bool shouldRetry = RunOnce(initial);
            initial = false;
            if (!shouldRetry || stopRequested_.load()) {
                break;
            }
            // デフォルト出力デバイス変更時は 500ms 待って再オープンする
            if (WaitForSingleObject(stopEvent_, 500) == WAIT_OBJECT_0) {
                break;
            }
        }

        if (comInited) {
            CoUninitialize();
        }
    }

    ChunkCallback callback_;
    std::atomic<bool> stopRequested_{false};
    std::mutex initMutex_;
    std::condition_variable initCv_;
    bool initDone_ = false;
    bool initOk_ = false;
    std::string initError_;
    HANDLE stopEvent_ = nullptr;
    std::thread thread_;
};

}  // namespace

std::unique_ptr<AudioSource> OpenAudioLoopback(AudioSource::ChunkCallback callback,
                                               std::string* error) {
    auto src = std::make_unique<WasapiLoopbackSource>(std::move(callback));
    if (!src->Start(error)) {
        return nullptr;
    }
    return src;
}

}  // namespace qvdp
