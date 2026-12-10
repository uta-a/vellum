// HEVC 動画モードの状態遷移（video_session.h）を確認する。ネットワークも VideoEncoder も使わない
#undef NDEBUG
#include <cassert>
#include <cstdio>

#include "video_session.h"

using namespace qvdp;

namespace {

// config の flags bit0 を立てていないサーバー（--video off、またはエンコーダ初期化失敗）は
// client_caps / keyframe_req を受けても無視する（互換性）
void TestUnsupportedIgnoresClientInput() {
    VideoSession session;
    assert(!session.Supported());

    session.OnClientCaps(true);
    assert(!session.NeedsFullLosslessSend());
    assert(!session.InVideoMode());

    session.RequestKeyframe();
    assert(!session.TakeNeedsIdr());
}

// 接続直後（可逆の画面をまだ送っていない）に client_caps(bit0=1) を受けたら、
// 可逆キーフレームを挟まずに動画モードへ入り、最初の hevc_frame は IDR になる
void TestEntersVideoModeDirectlyOnCaps() {
    VideoSession session;
    session.SetSupported(true);
    assert(session.WaitingForCaps());

    session.OnClientCaps(true);
    assert(!session.WaitingForCaps());
    assert(session.InVideoMode());
    assert(!session.NeedsFullLosslessSend());
    assert(session.TakeNeedsIdr());
    assert(!session.TakeNeedsIdr());  // 取り出したら下りる
}

// client_caps が遅れて、先に可逆の全タイルを送った後に届いた（または旧クライアントの期限切れの後）
// ときは、可逆キーフレームを送り終えてから動画モードへ入る
void TestEntersVideoModeAfterLosslessKeyframe() {
    VideoSession session;
    session.SetSupported(true);
    session.OnFullLosslessSent();  // client_caps の待ちが期限切れになり、可逆で送った
    assert(!session.WaitingForCaps());
    assert(!session.InVideoMode());

    session.OnClientCaps(true);
    assert(!session.InVideoMode());
    assert(session.NeedsFullLosslessSend());  // 可逆キーフレームを送る必要がある
    assert(!session.TakeNeedsIdr());          // まだ動画モードではないので IDR 要求はない

    session.OnFullLosslessSent();
    assert(session.InVideoMode());
    assert(!session.NeedsFullLosslessSend());
    assert(session.TakeNeedsIdr());  // 最初の hevc_frame は IDR
}

// client_caps(bit0=0) を受けたら待つのをやめ、可逆のまま動く
void TestCapsWithoutHevcStopsWaiting() {
    VideoSession session;
    session.SetSupported(true);
    session.OnClientCaps(false);
    assert(!session.WaitingForCaps());
    assert(!session.InVideoMode());
    assert(!session.NeedsFullLosslessSend());
}

// keyframe_req や resend_req(count=0) 相当の RequestKeyframe は、届いた分を 1 回にまとめる
void TestKeyframeRequestsCoalesce() {
    VideoSession session;
    session.SetSupported(true);
    session.OnClientCaps(true);
    session.OnFullLosslessSent();
    assert(session.TakeNeedsIdr());  // 動画モードに入った直後の 1 回を消費しておく

    session.RequestKeyframe();
    session.RequestKeyframe();
    session.RequestKeyframe();
    assert(session.TakeNeedsIdr());
    assert(!session.TakeNeedsIdr());  // 3 回分が 1 回にまとまっている
}

// 解像度が変わって config を送り直したら、次の hevc_frame を IDR にする
void TestConfigResentForcesIdr() {
    VideoSession session;
    session.SetSupported(true);
    session.OnClientCaps(true);
    session.OnFullLosslessSent();
    assert(session.TakeNeedsIdr());

    session.OnConfigResent();
    assert(session.TakeNeedsIdr());
    assert(session.InVideoMode());
    assert(!session.NeedsFullLosslessSend());
}

// client_caps で bit0=0 を受けたら動画モードを抜け、全タイルを送り直してから
// tile_hashes を再開できる状態になる
void TestExitsVideoModeAndRefines() {
    VideoSession session;
    session.SetSupported(true);
    session.OnClientCaps(true);
    session.OnFullLosslessSent();
    assert(session.InVideoMode());

    session.OnClientCaps(false);
    assert(!session.InVideoMode());
    assert(session.NeedsRefine());
    assert(session.NeedsFullLosslessSend());

    // リファインの全タイルを送り終えるまでは、まだ動画モードに入らない
    session.OnFullLosslessSent();
    assert(!session.NeedsRefine());
    assert(!session.InVideoMode());
    assert(!session.NeedsFullLosslessSend());
}

// エンコーダの再初期化が解像度変更で失敗した（SetSupported(false)）場合、動画モード中だったら
// 同様にリファインへ抜ける
void TestSetUnsupportedWhileInVideoModeRefines() {
    VideoSession session;
    session.SetSupported(true);
    session.OnClientCaps(true);
    session.OnFullLosslessSent();
    assert(session.InVideoMode());
    assert(session.TakeNeedsIdr());  // 動画モードに入った直後の 1 回を消費しておく

    session.SetSupported(false);
    assert(!session.InVideoMode());
    assert(session.NeedsRefine());

    // Supported() が false の間は、client_caps や keyframe_req を受けても無視する
    session.OnClientCaps(true);
    session.RequestKeyframe();
    session.OnFullLosslessSent();  // リファインの送信が完了
    assert(!session.NeedsRefine());
    assert(!session.InVideoMode());  // Supported() が false のままなので動画モードには入らない
    assert(!session.TakeNeedsIdr());
}

// 接続直後の初回キーフレーム送信では、client_caps をまだ受けていないので動画モードに入らない
void TestInitialKeyframeDoesNotEnterVideoModeWithoutCaps() {
    VideoSession session;
    session.SetSupported(true);
    assert(!session.NeedsFullLosslessSend());

    // 接続直後の可逆キーフレームは client_caps と無関係に送るが、通知しても無害
    session.OnFullLosslessSent();
    assert(!session.InVideoMode());
    assert(!session.NeedsFullLosslessSend());
}

// エンコード失敗が 3 回続いたら作り直し、作り直し後にまた 3 回続いたらあきらめる。
// 途中で成功すれば連続回数は 0 に戻り、SetSupported で作り直し済みの記録も消える
void TestEncodeFailureEscalation() {
    VideoSession session;
    session.SetSupported(true);

    assert(session.OnEncodeFailure() == EncodeFailureAction::kNone);
    assert(session.OnEncodeFailure() == EncodeFailureAction::kNone);
    session.OnEncodeSuccess();
    assert(session.OnEncodeFailure() == EncodeFailureAction::kNone);
    assert(session.OnEncodeFailure() == EncodeFailureAction::kNone);
    assert(session.OnEncodeFailure() == EncodeFailureAction::kRebuildEncoder);

    assert(session.OnEncodeFailure() == EncodeFailureAction::kNone);
    assert(session.OnEncodeFailure() == EncodeFailureAction::kNone);
    assert(session.OnEncodeFailure() == EncodeFailureAction::kGiveUp);

    session.SetSupported(true);
    assert(session.OnEncodeFailure() == EncodeFailureAction::kNone);
    assert(session.OnEncodeFailure() == EncodeFailureAction::kNone);
    assert(session.OnEncodeFailure() == EncodeFailureAction::kRebuildEncoder);
}

// 静止リファイン: 実フレーム送信後に一定間隔で指定回数だけ発火し、完了後は 0fps へ落ちる
void TestStaticRefiner() {
    using Clock = StaticRefiner::Clock;
    StaticRefiner refiner(3, std::chrono::milliseconds(30));
    const Clock::time_point t0 = Clock::now();

    assert(!refiner.HasPending());
    assert(!refiner.IsDue(t0));

    // コンテンツフレーム送信で 3 回予約される
    refiner.OnContentEncoded(t0);
    assert(refiner.HasPending());
    assert(refiner.Remaining() == 3);
    assert(!refiner.IsDue(t0 + std::chrono::milliseconds(29)));
    assert(refiner.IsDue(t0 + std::chrono::milliseconds(30)));

    // 1 回目のリファイン送信
    const Clock::time_point t1 = t0 + std::chrono::milliseconds(30);
    refiner.OnRefineEncoded(t1);
    assert(refiner.Remaining() == 2);
    assert(!refiner.IsDue(t1 + std::chrono::milliseconds(10)));
    assert(refiner.IsDue(t1 + std::chrono::milliseconds(30)));

    // 途中で実コンテンツが届いたら残り回数が 3 回にリセットされる
    const Clock::time_point t2 = t1 + std::chrono::milliseconds(35);
    refiner.OnContentEncoded(t2);
    assert(refiner.Remaining() == 3);

    // 3 回すべて消化すると予約が空になる
    refiner.OnRefineEncoded(t2 + std::chrono::milliseconds(30));
    refiner.OnRefineEncoded(t2 + std::chrono::milliseconds(60));
    refiner.OnRefineEncoded(t2 + std::chrono::milliseconds(90));
    assert(!refiner.HasPending());
    assert(!refiner.IsDue(t2 + std::chrono::seconds(10)));

    // Reset で即クリアされ、再予約できる
    refiner.OnContentEncoded(t2 + std::chrono::seconds(1));
    assert(refiner.HasPending());
    refiner.Reset();
    assert(!refiner.HasPending());
    refiner.OnContentEncoded(t2 + std::chrono::seconds(2));
    assert(refiner.Remaining() == 3);

    // 境界条件: 0回 / 負数 / 0ms間隔 / 0 での OnRefineEncoded が安全に振る舞うこと
    StaticRefiner disabled(0, std::chrono::milliseconds(0));
    disabled.OnContentEncoded(t0);
    assert(!disabled.HasPending());
    disabled.OnRefineEncoded(t0);
    assert(disabled.Remaining() == 0);

    StaticRefiner clamped(-5, std::chrono::milliseconds(-10));
    clamped.OnContentEncoded(t0);
    assert(!clamped.HasPending());

    StaticRefiner minInterval(1, std::chrono::milliseconds(0));
    minInterval.OnContentEncoded(t0);
    assert(!minInterval.IsDue(t0));
    assert(minInterval.IsDue(t0 + std::chrono::milliseconds(1)));
    minInterval.OnRefineEncoded(t0 + std::chrono::milliseconds(1));
    minInterval.OnRefineEncoded(t0 + std::chrono::milliseconds(2));  // アンダーフローしない
    assert(minInterval.Remaining() == 0);
}

}  // namespace

int main() {
    TestEncodeFailureEscalation();
    TestStaticRefiner();
    TestUnsupportedIgnoresClientInput();
    TestEntersVideoModeDirectlyOnCaps();
    TestEntersVideoModeAfterLosslessKeyframe();
    TestCapsWithoutHevcStopsWaiting();
    TestKeyframeRequestsCoalesce();
    TestConfigResentForcesIdr();
    TestExitsVideoModeAndRefines();
    TestSetUnsupportedWhileInVideoModeRefines();
    TestInitialKeyframeDoesNotEnterVideoModeWithoutCaps();
    std::printf("test_video_session: ok\n");
    return 0;
}
