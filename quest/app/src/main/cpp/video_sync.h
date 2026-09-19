#pragma once

#include <cstdint>

// 動画モード（HEVC）の同期規則のうち、状態判定だけを切り出したもの（docs/protocol.md 「同期規則」）。
// ソケットにも Android にも依存しないので、ホスト上の単体テスト（tests/）からそのまま呼べる。
// 実際のデコーダへの投入・keyframe_req の送信は呼び出し側（net_client.cpp）が行う。
//
// IDR 待ちの間（接続直後、config 変更後、デコーダをリセットした後、keyframe_req を送った後）に
// 届いた IDR 以外の hevc_frame は捨てて keyframe_req を送る。keyframe_req は 1 秒に 1 回まで。
class VideoSync {
public:
    // 接続直後・config が変わった直後・デコーダをリセットした直後に呼ぶ。IDR 待ちに戻る
    void Reset();

    // hevc_frame を受け取ったときに呼ぶ。デコーダへ渡してよいかを返す。
    // IDR 待ちでなければ常に true。IDR 待ちで IDR を受けたときも true になり、以降は IDR 待ちが外れる。
    // IDR 待ちで IDR 以外を受けたときは false（呼び出し側はそのフレームを捨てて keyframe_req を検討する）
    bool AcceptFrame(bool isIdr);

    // keyframe_req を送るべきかを判定する。nowMicros は steady_clock のマイクロ秒。
    // 1 秒に 1 回までという制限を守り、送ってよいなら true を返して内部の最終送信時刻を更新する
    // （呼び出した時点で消費するので、呼び出し側は true を受けたら実際に送ること）
    bool ShouldRequestKeyframe(int64_t nowMicros);

    bool WaitingForIdr() const { return waitingForIdr_; }

    // デコーダへの投入（QueueAccessUnit）が詰まっている（背圧）間の計測を開始する。
    // 既に計測中なら何もしない（最初に詰まった時刻を保持し続ける）
    void BeginBackpressure(int64_t nowMicros);
    // 投入できた・デコーダが無くなった等で背圧の状態が解消したときに呼ぶ。計測を止める
    void EndBackpressure();
    // BeginBackpressure から kBackpressureTimeoutMicros 以上経っていれば true。
    // 計測していなければ false（呼び出し側はそのフレームを諦めて捨てる目安に使う）
    bool BackpressureTimedOut(int64_t nowMicros) const;

private:
    static constexpr int64_t kMinIntervalMicros = 1000000;  // 1 秒に 1 回まで
    // 背圧が始まってからこれだけ経ったら諦める目安。詰まったまま受信スレッドを長く止めると
    // ping/pong・生存確認（tile_hashes 等）が止まってしまうため
    static constexpr int64_t kBackpressureTimeoutMicros = 200000;  // 200ms

    bool waitingForIdr_ = true;
    bool hasLastRequest_ = false;
    int64_t lastRequestMicros_ = 0;

    bool backpressureActive_ = false;
    int64_t backpressureStartMicros_ = 0;
};
