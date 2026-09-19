// hevc_frame の IDR 待ち判定と keyframe_req の送信間隔制限を、ソケットも AMediaCodec もなしで
// ホスト上から検証する（docs/protocol.md 「同期規則」）
#undef NDEBUG
#include <cassert>
#include <cstdio>

#include "video_sync.h"

namespace {

// 起動から数日ぶんの値を使い、桁あふれや基準時刻依存のバグを起こしていないか兼ねて確かめる
constexpr int64_t kBase = 300ll * 24 * 3600 * 1000 * 1000;

// 1: 接続直後（デフォルト状態）は IDR 待ちで、IDR 以外を捨てる
void TestWaitsForIdrInitially() {
    VideoSync sync;
    assert(sync.WaitingForIdr());
    assert(!sync.AcceptFrame(false));
    assert(sync.WaitingForIdr());

    // IDR を受けたら通り、以降は IDR 待ちが外れる
    assert(sync.AcceptFrame(true));
    assert(!sync.WaitingForIdr());
    assert(sync.AcceptFrame(false));
    assert(sync.AcceptFrame(true));
}

// config 変更後・デコーダをリセットした後も同じ IDR 待ちに戻る（Reset は同じ操作）
void TestResetReturnsToWaitingForIdr() {
    VideoSync sync;
    assert(sync.AcceptFrame(true));
    assert(!sync.WaitingForIdr());

    sync.Reset();
    assert(sync.WaitingForIdr());
    assert(!sync.AcceptFrame(false));
    assert(sync.AcceptFrame(true));
    assert(!sync.WaitingForIdr());
}

// keyframe_req は 1 秒に 1 回まで
void TestKeyframeRequestRateLimit() {
    VideoSync sync;
    assert(sync.ShouldRequestKeyframe(kBase));
    // 999999us 後（1 秒未満）はまだ送れない
    assert(!sync.ShouldRequestKeyframe(kBase + 999999));
    // ちょうど 1 秒後は送れる
    assert(sync.ShouldRequestKeyframe(kBase + 1000000));
    // 送った直後はまた 1 秒待つ
    assert(!sync.ShouldRequestKeyframe(kBase + 1000001));
    assert(sync.ShouldRequestKeyframe(kBase + 2000001));

    // 時刻が巻き戻る（起動直後の異常値等）ようなケースでも例外なく false を返す
    assert(!sync.ShouldRequestKeyframe(kBase));
}

// 背圧の計測: 開始から 200ms 未満はタイムアウトせず、200ms 以上でタイムアウトする
void TestBackpressureTimeout() {
    VideoSync sync;
    // 計測していない間は常に false
    assert(!sync.BackpressureTimedOut(kBase));

    sync.BeginBackpressure(kBase);
    assert(!sync.BackpressureTimedOut(kBase + 199999));
    assert(sync.BackpressureTimedOut(kBase + 200000));

    // EndBackpressure で計測を止めれば、以降は false に戻る
    sync.EndBackpressure();
    assert(!sync.BackpressureTimedOut(kBase + 1000000));

    // 2 回目の BeginBackpressure は最初に詰まった時刻を保持する（詰まり始めから 200ms で判定する）
    sync.BeginBackpressure(kBase);
    sync.BeginBackpressure(kBase + 100000);  // 既に計測中なので無視される
    assert(!sync.BackpressureTimedOut(kBase + 199999));
    assert(sync.BackpressureTimedOut(kBase + 200000));
}

}  // namespace

int main() {
    TestWaitsForIdrInitially();
    TestResetReturnsToWaitingForIdr();
    TestKeyframeRequestRateLimit();
    TestBackpressureTimeout();
    std::printf("test_video_sync: ok\n");
    return 0;
}
