#pragma once

// HEVC 動画モード（docs/protocol.md の「動画モード」節）の状態遷移。
// ネットワーク入出力や VideoEncoder には触れず、判定だけを行う（pc/tests/test_video_session.cpp
// で単体テストできるようにするための切り出し）。呼び出し側（main.cpp の RunSession）は
// 1 クライアント接続につき 1 個のインスタンスを持つ。

namespace qvdp {

// videoEncoder->Encode() が連続で失敗したときに呼び出し側が取るべき行動
// （VideoSession::OnEncodeFailure() の戻り値）
enum class EncodeFailureAction {
    kNone,            // まだしきい値に達していない。RequestKeyframe() 相当だけで様子を見る
    kRebuildEncoder,  // 連続失敗がしきい値に達した。エンコーダを 1 回作り直す
    kGiveUp,          // 作り直し後もしきい値に達した。動画モードをあきらめる（SetSupported(false) を呼ぶこと）
};

class VideoSession {
public:
    // config の flags bit0（サーバーが hevc_frame を送れる）を立てているかどうか。
    // --video hevc でエンコーダの初期化に成功したときに true、解像度変更でのエンコーダの
    // 再初期化に失敗したときは false にする。false にした瞬間、動画モード中だったら
    // 動画モードを抜けてリファイン（NeedsRefine）が要る状態になる
    void SetSupported(bool supported);
    bool Supported() const { return supported_; }

    // type=8 client_caps（bit0: クライアントが HEVC をデコードできる）を受けたときに呼ぶ。
    // Supported() が false のサーバーが受けても無視する（互換性。docs/protocol.md）
    void OnClientCaps(bool hevcCapable);

    // type=9 keyframe_req、または動画モード中に届いた count=0 の resend_req を受けたときに呼ぶ。
    // 次の hevc_frame を IDR にする。Supported() が false なら無視する
    void RequestKeyframe();

    // 解像度が変わって config を送り直したときに呼ぶ。次の hevc_frame を IDR にする。
    // エンコーダの再初期化そのものは呼び出し側の責任（失敗したら SetSupported(false) を呼ぶこと）
    void OnConfigResent();

    // 可逆の全タイル（tile_batch のキーフレーム・リファイン）を実際に送り終えた直後に呼ぶ。
    // リファイン待ちならそれを解消し、そうでなくクライアントが対応していれば動画モードへ入る
    // （次の hevc_frame を IDR にする）
    void OnFullLosslessSent();

    // 接続直後、まだ client_caps も可逆の全タイルも届いていない間は true。呼び出し側は
    // この間は可逆キーフレームを送らずに client_caps を待つ（--video hevc では最初から動画にする）。
    // 待ち時間の上限（旧クライアントは client_caps を送らない）は呼び出し側が決める
    bool WaitingForCaps() const { return supported_ && !capsReceived_ && !losslessShown_; }

    // 今 hevc_frame を送ってよいか（tile_batch / tile_hashes は止める）
    bool InVideoMode() const { return inVideoMode_; }

    // 動画モードを抜けた・まだ入っていないが、可逆の全タイルを今すぐ送る必要があるか
    // （呼び出し側はこれが true の間、tile_batch のキーフレーム相当を送ってから
    // OnFullLosslessSent() を呼ぶ）
    bool NeedsFullLosslessSend() const;

    // 動画モードを抜けて全タイルを送り直している最中か（tile_hashes をまだ再開してはいけない）
    bool NeedsRefine() const { return needsRefine_; }

    // 次に送る hevc_frame を IDR にする必要があるか。取り出すと下りる（1 回にまとめる）
    bool TakeNeedsIdr();

    // videoEncoder->Encode() が失敗した直後に呼ぶ。連続失敗回数を数え、しきい値
    // （kMaxConsecutiveEncodeFailures）に達したらエンコーダの作り直しを、作り直し後の
    // 連続失敗でしきい値に達したらあきらめを指示する。呼び出し側は kRebuildEncoder では
    // 実際にエンコーダを作り直し、それが失敗するか kGiveUp が返ったら SetSupported(false) を呼ぶこと
    EncodeFailureAction OnEncodeFailure();

    // videoEncoder->Encode() が成功した直後に呼ぶ。連続失敗回数をリセットする
    void OnEncodeSuccess();

private:
    void ExitVideoModeIfActive();

    bool supported_ = false;
    bool clientWantsVideo_ = false;
    bool inVideoMode_ = false;
    bool needsRefine_ = false;
    bool needsIdr_ = false;
    bool capsReceived_ = false;   // Supported() の間に client_caps を 1 回でも受けたか
    bool losslessShown_ = false;  // 可逆の全タイルを 1 回でも送り終えたか
    int consecutiveEncodeFailures_ = 0;
    bool encoderRebuilt_ = false;  // しきい値に達してエンコーダを作り直した後、まだ次の判定待ちか
};

}  // namespace qvdp
