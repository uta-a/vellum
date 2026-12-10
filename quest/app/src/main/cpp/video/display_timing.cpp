#include "display_timing.h"

#include <algorithm>
#include <cmath>

void NetLatency::Merge(const NetLatency& sample) {
    tiles += sample.tiles;
    endSumMicros += sample.endSumMicros;
    endMaxMicros = std::max(endMaxMicros, sample.endMaxMicros);
    displayTiles += sample.displayTiles;
    displaySumMicros += sample.displaySumMicros;
    displayMaxMicros = std::max(displayMaxMicros, sample.displayMaxMicros);
}

double NetLatency::EndAverageMs() const {
    return tiles == 0 ? 0.0 : static_cast<double>(endSumMicros) / static_cast<double>(tiles) / 1000.0;
}

double NetLatency::DisplayAverageMs() const {
    if (displayTiles == 0) {
        return 0.0;
    }
    return static_cast<double>(displaySumMicros) / static_cast<double>(displayTiles) / 1000.0;
}

void LatencyAccumulator::Add(int64_t receivedMicros) {
    if (tiles_ == 0) {
        baseMicros_ = receivedMicros;
        oldestMicros_ = receivedMicros;
    }
    offsetSumMicros_ += receivedMicros - baseMicros_;
    oldestMicros_ = std::min(oldestMicros_, receivedMicros);
    ++tiles_;
}

NetLatency LatencyAccumulator::Take(int64_t endMicros, bool hasDisplay, int64_t displayMicros) {
    NetLatency latency;
    if (tiles_ == 0) {
        return latency;
    }
    // Σ(t - received_i) = n * (t - base) - Σ(received_i - base)
    const int64_t tiles = static_cast<int64_t>(tiles_);
    latency.tiles = tiles_;
    latency.endSumMicros = tiles * (endMicros - baseMicros_) - offsetSumMicros_;
    latency.endMaxMicros = endMicros - oldestMicros_;
    if (hasDisplay) {
        latency.displayTiles = tiles_;
        latency.displaySumMicros = tiles * (displayMicros - baseMicros_) - offsetSumMicros_;
        latency.displayMaxMicros = displayMicros - oldestMicros_;
    }
    Reset();
    return latency;
}

void LatencyAccumulator::Reset() {
    tiles_ = 0;
    baseMicros_ = 0;
    offsetSumMicros_ = 0;
    oldestMicros_ = 0;
}

float SelectRefreshRate(const std::vector<float>& rates, int requestedHz, bool* matched) {
    *matched = false;
    if (rates.empty()) {
        return 0.0f;
    }
    const float maxRate = *std::max_element(rates.begin(), rates.end());
    if (requestedHz <= 0) {
        *matched = true;
        return maxRate;
    }
    const auto match = std::find_if(rates.begin(), rates.end(), [&](float rate) {
        return std::fabs(rate - static_cast<float>(requestedHz)) <= 0.5f;
    });
    if (match == rates.end()) {
        return maxRate;
    }
    *matched = true;
    return *match;
}
