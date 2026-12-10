#include "video_session.h"

namespace qvdp {

namespace {
// 動画モード中の連続エンコード失敗がこの回数に達したら、エンコーダを作り直す（1 回だけ）。
// 作り直し後にまた同じ回数に達したらあきらめる（VideoSession::OnEncodeFailure）
constexpr int kMaxConsecutiveEncodeFailures = 3;
}  // namespace

StaticRefiner::StaticRefiner(int refineCount, Clock::duration interval)
    : refineCount_(refineCount > 0 ? refineCount : 0),
      interval_(interval > Clock::duration::zero() ? interval : std::chrono::milliseconds(1)) {}

void StaticRefiner::OnContentEncoded(Clock::time_point now) {
    remaining_ = refineCount_;
    nextAt_ = now + interval_;
}

void StaticRefiner::OnRefineEncoded(Clock::time_point now) {
    if (remaining_ > 0) {
        --remaining_;
        nextAt_ = now + interval_;
    }
}

void StaticRefiner::Reset() {
    remaining_ = 0;
}

void VideoSession::SetSupported(bool supported) {
    supported_ = supported;
    // Supported() が切り替わるたびに、エンコード失敗の連続回数と作り直し済みかどうかを
    // 数え直す（新しいエンコーダでの判定を前のエンコーダの失敗歴に引き継がない）
    consecutiveEncodeFailures_ = 0;
    encoderRebuilt_ = false;
    if (!supported_) {
        ExitVideoModeIfActive();
    }
}

void VideoSession::OnClientCaps(bool hevcCapable) {
    // config の flags bit0 を立てていないサーバーが client_caps を受けても、互換性のため無視する
    if (!supported_) {
        return;
    }
    capsReceived_ = true;
    clientWantsVideo_ = hevcCapable;
    if (!hevcCapable) {
        ExitVideoModeIfActive();
        return;
    }
    // まだ可逆の画面を 1 枚も送っていなければ、可逆キーフレームを挟まず最初から動画にする
    if (!losslessShown_ && !inVideoMode_) {
        inVideoMode_ = true;
        needsIdr_ = true;
    }
}

void VideoSession::RequestKeyframe() {
    if (!supported_) {
        return;
    }
    needsIdr_ = true;
}

void VideoSession::OnConfigResent() {
    if (!supported_) {
        return;
    }
    needsIdr_ = true;
}

void VideoSession::OnFullLosslessSent() {
    losslessShown_ = true;
    if (needsRefine_) {
        needsRefine_ = false;
        return;
    }
    if (supported_ && clientWantsVideo_ && !inVideoMode_) {
        inVideoMode_ = true;
        needsIdr_ = true;
    }
}

bool VideoSession::NeedsFullLosslessSend() const {
    return needsRefine_ || (supported_ && clientWantsVideo_ && !inVideoMode_);
}

bool VideoSession::TakeNeedsIdr() {
    if (!needsIdr_) {
        return false;
    }
    needsIdr_ = false;
    return true;
}

EncodeFailureAction VideoSession::OnEncodeFailure() {
    ++consecutiveEncodeFailures_;
    if (consecutiveEncodeFailures_ < kMaxConsecutiveEncodeFailures) {
        return EncodeFailureAction::kNone;
    }
    consecutiveEncodeFailures_ = 0;
    if (encoderRebuilt_) {
        return EncodeFailureAction::kGiveUp;
    }
    encoderRebuilt_ = true;
    return EncodeFailureAction::kRebuildEncoder;
}

void VideoSession::OnEncodeSuccess() {
    consecutiveEncodeFailures_ = 0;
}

void VideoSession::ExitVideoModeIfActive() {
    if (inVideoMode_) {
        inVideoMode_ = false;
        needsRefine_ = true;
    }
}

}  // namespace qvdp
