#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

// 単一プロデューサ（受信スレッド）・単一コンシューマ（AAudio コールバック）向けの
// ロックフリー PCM16 リングバッファ。OS・Android 非依存なのでホストで単体テストできる。
// - 64bit カウンタ（uint64_t）で 32bit ラップアラウンドを排除
// - コンシューマ側（Pop）で高水位超過時に古いフレームを間引いて遅延上限を保つ
// - アンダーラン時はジッタ吸収用の短いプライミング（15ms）後に再生を再開

class AudioRingBuffer {
public:
    explicit AudioRingBuffer(size_t capacitySamples = 48000 * 2 * 80 / 1000)
        : capacity_(std::max<size_t>(capacitySamples & ~static_cast<size_t>(1), 1024)),
          buf_(capacity_, 0),
          highWater_(capacity_ * 3 / 4 & ~static_cast<size_t>(1)),
          targetWater_(capacity_ / 3 & ~static_cast<size_t>(1)),
          primeWater_(std::min<size_t>(48000 * 2 * 15 / 1000, capacity_ / 2) &
                      ~static_cast<size_t>(1)) {}

    size_t CapacitySamples() const { return capacity_; }

    size_t AvailableSamples() const {
        // readPos_ を先に読むことで、並列 Pop による unsigned アンダーフローを防ぐ
        const uint64_t r = readPos_.load(std::memory_order_acquire);
        const uint64_t w = writePos_.load(std::memory_order_acquire);
        return w > r ? static_cast<size_t>(std::min<uint64_t>(w - r, capacity_)) : 0;
    }

    // プロデューサスレッド（受信スレッド）から呼ぶ。常に偶数サンプル（ステレオ境界）で書き込む
    void Push(const int16_t* samples, size_t count) {
        if (samples == nullptr) {
            return;
        }
        count &= ~static_cast<size_t>(1);
        if (count == 0) {
            return;
        }
        if (count > capacity_) {
            const size_t skip = (count - capacity_) & ~static_cast<size_t>(1);
            samples += skip;
            count -= skip;
            if (count > capacity_) {
                count = capacity_;
            }
        }

        const uint64_t w = writePos_.load(std::memory_order_relaxed);
        const uint64_t r = readPos_.load(std::memory_order_acquire);
        const size_t used = w > r ? static_cast<size_t>(std::min<uint64_t>(w - r, capacity_)) : 0;
        const size_t freeSpace = (capacity_ - used) & ~static_cast<size_t>(1);
        if (count > freeSpace) {
            count = freeSpace;
            if (count == 0) {
                return;
            }
        }

        const size_t pos = static_cast<size_t>(w % capacity_);
        const size_t first = std::min(count, capacity_ - pos);
        std::memcpy(buf_.data() + pos, samples, first * sizeof(int16_t));
        if (count > first) {
            std::memcpy(buf_.data(), samples + first, (count - first) * sizeof(int16_t));
        }
        writePos_.store(w + count, std::memory_order_release);
    }

    // コンシューマスレッド（AAudio コールバック）から呼ぶ。足りない分は 0（無音）で埋める。
    // 実際にバッファから読めたサンプル数を返す
    size_t Pop(int16_t* out, size_t count, float gain = 1.0f, bool enablePriming = false) {
        if (out == nullptr || count == 0) {
            return 0;
        }
        const uint64_t w = writePos_.load(std::memory_order_acquire);
        uint64_t r = readPos_.load(std::memory_order_relaxed);
        size_t avail = w > r ? static_cast<size_t>(std::min<uint64_t>(w - r, capacity_)) : 0;

        // クロックドリフト等で遅延が積み上がったら古いサンプルを捨てて targetWater_ へ戻す
        if (avail > highWater_ && avail > targetWater_ + count) {
            const size_t drop = (avail - targetWater_) & ~static_cast<size_t>(1);
            r += drop;
            avail -= drop;
            readPos_.store(r, std::memory_order_release);
        }

        if (enablePriming && priming_) {
            if (avail < primeWater_) {
                std::memset(out, 0, count * sizeof(int16_t));
                return 0;
            }
            priming_ = false;
        }

        const size_t toRead = std::min(avail, count);
        if (toRead > 0) {
            const size_t pos = static_cast<size_t>(r % capacity_);
            const size_t first = std::min(toRead, capacity_ - pos);
            if (gain == 1.0f) {
                std::memcpy(out, buf_.data() + pos, first * sizeof(int16_t));
                if (toRead > first) {
                    std::memcpy(out + first, buf_.data(), (toRead - first) * sizeof(int16_t));
                }
            } else if (gain <= 0.0f) {
                std::memset(out, 0, toRead * sizeof(int16_t));
            } else {
                for (size_t i = 0; i < first; ++i) {
                    const float scaled = static_cast<float>(buf_[pos + i]) * gain;
                    out[i] = static_cast<int16_t>(std::clamp(scaled, -32768.0f, 32767.0f));
                }
                for (size_t i = first; i < toRead; ++i) {
                    const float scaled = static_cast<float>(buf_[i - first]) * gain;
                    out[i] = static_cast<int16_t>(std::clamp(scaled, -32768.0f, 32767.0f));
                }
            }
            readPos_.store(r + toRead, std::memory_order_release);
        }

        if (toRead < count) {
            std::memset(out + toRead, 0, (count - toRead) * sizeof(int16_t));
            if (enablePriming) {
                priming_ = true;
            }
        }
        return toRead;
    }

    void Clear() {
        const uint64_t w = writePos_.load(std::memory_order_acquire);
        readPos_.store(w, std::memory_order_release);
        priming_ = true;
    }

private:
    const size_t capacity_;
    std::vector<int16_t> buf_;
    const size_t highWater_;
    const size_t targetWater_;
    const size_t primeWater_;
    bool priming_ = true;
    std::atomic<uint64_t> writePos_{0};
    std::atomic<uint64_t> readPos_{0};
};
