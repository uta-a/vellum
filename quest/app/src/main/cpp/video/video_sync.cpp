#include "video_sync.h"

void VideoSync::Reset() {
    waitingForIdr_ = true;
}

bool VideoSync::AcceptFrame(bool isIdr) {
    if (waitingForIdr_) {
        if (!isIdr) {
            return false;
        }
        waitingForIdr_ = false;
    }
    return true;
}

bool VideoSync::ShouldRequestKeyframe(int64_t nowMicros) {
    if (hasLastRequest_ && nowMicros - lastRequestMicros_ < kMinIntervalMicros) {
        return false;
    }
    hasLastRequest_ = true;
    lastRequestMicros_ = nowMicros;
    return true;
}

void VideoSync::BeginBackpressure(int64_t nowMicros) {
    if (backpressureActive_) {
        return;
    }
    backpressureActive_ = true;
    backpressureStartMicros_ = nowMicros;
}

void VideoSync::EndBackpressure() {
    backpressureActive_ = false;
}

bool VideoSync::BackpressureTimedOut(int64_t nowMicros) const {
    if (!backpressureActive_) {
        return false;
    }
    return nowMicros - backpressureStartMicros_ >= kBackpressureTimeoutMicros;
}
