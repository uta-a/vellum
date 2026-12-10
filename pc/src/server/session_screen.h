#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>

#include "frame_source.h"
#include "server.h"
#include "server_runner.h"
#include "tiles.h"
#include "video_session.h"

// 画面 1 つぶんの送信（docs/phase9-design.md の SessionScreen）。画面の出どころ（FrameSource）、
// VideoEncoder、TileGrid、VideoSession、画面の統計を持ち、接続ごとに自分のスレッドで
// キャプチャ〜差分/動画〜送信のループを回す。ソケットと送信の排他は Server、画面ごとの
// 受信側の状態（batch_ack・再送要求・client_caps・keyframe_req）は ScreenChannel が持つ。
// 接続全体の ping と往復時間は screen 0（接続中ずっと存在する）が受け持つ。

namespace qvdp {

class VideoEncoder;

// 1 秒ごとの集計が終わるたびに StatsCallback へ渡す、この画面の統計（[stat]/[lat] の一部）
struct ScreenStats {
    std::string mode;  // "lossless" | "video"
    double sentFps = 0.0;
    double sentKiBps = 0.0;
    double rttMs = -1.0;           // 負値は未計測（screen 0 以外も常に負値）
    double totalLatencyMs = -1.0;  // [lat] total（負値は未計測）
    double encodeLatencyMs = -1.0; // [lat] enc（負値は未計測）
    bool idle = false;
};

class SessionScreen {
public:
    // ログ行（末尾に改行を含む）を受け取る
    using LogCallback = std::function<void(const std::string& line)>;
    using StatsCallback = std::function<void(const ScreenStats& stats)>;

    // 最初のフレームを送った・ループが終わった、を知らせる（画面のスレッドから呼ばれる）
    using EventCallback = std::function<void()>;

    // source は開いた状態で渡す。以降、この画面が破棄されるまで持ち続ける（接続をまたいで使う）。
    // screenCount はサーバーが送る画面の数。2 以上なら screen 0 の config の flags bit1
    // （複数画面を送れる）を立て、screen 0 以外のログ行に画面の印を付ける
    SessionScreen(uint32_t screenId, size_t screenCount, std::unique_ptr<FrameSource> source,
                  const ServerConfig& config, LogCallback log, StatsCallback stats);
    ~SessionScreen();
    SessionScreen(const SessionScreen&) = delete;
    SessionScreen& operator=(const SessionScreen&) = delete;

    uint32_t Id() const { return screenId_; }
    FrameSource& Source() { return *source_; }

    // StartSession より前に 1 回だけ設定する（省略可）
    void SetEventNotifier(EventCallback notify) { event_ = std::move(notify); }

    // 1 接続ぶんのループを自分のスレッドで始める。前の接続のループは Wait() で畳んでおくこと。
    // server・channel は Wait() が戻るまで生きていること
    void StartSession(Server& server, ScreenChannel& channel);

    // 今の接続で、最初の tile_batch か hevc_frame を送り終えたか（次の画面を始める目安）
    bool FirstFrameSent() const { return firstFrameSent_.load(); }

    // StartSession で始めたループが終わったか（WaitSession がすぐ戻る）
    bool SessionFinished() const { return sessionFinished_.load(); }

    // StartSession で始めたループが終わるまで待つ（切断・停止要求・画面の出どころの失敗）
    SessionEnd WaitSession();

    // 停止を要求する。どのスレッドから呼んでもよい。一度立てたら戻さない
    // （この画面を作り直さない限り、以降の StartSession のループもすぐ抜ける）
    void RequestStop();

private:
    // 統計 1 行ぶんの所要時間（ミリ秒）の集計。平均と最大を出す
    struct TimingStat {
        size_t count = 0;
        double totalMs = 0.0;
        double maxMs = 0.0;

        void Add(std::chrono::steady_clock::duration elapsed);
    };

    // 1 秒ごとに数え直す統計
    struct StatCounters {
        size_t frames = 0;
        size_t changedTiles = 0;
        size_t rawBytes = 0;
        size_t encodedBytes = 0;
        size_t packetBytes = 0;
        // 流量制御で tile_batch（動画モードなら hevc_frame）を見送ったフレームの数
        // （画面が更新されたのに送らなかった周回）
        size_t skippedFrames = 0;
        // 動画モードで送った hevc_frame のうち IDR だった数
        size_t idrCount = 0;
        // この 1 秒に hevc_frame を送ったか（mode= の表示に使う。動画モードの出入りが 1 秒の
        // 途中で起きても、その 1 秒に動画を送っていれば mode=video と出す）
        size_t videoFrames = 0;
        // 遅延の内訳
        TimingStat captureLatency;
        TimingStat wait;
        TimingStat diff;
        TimingStat encode;
        TimingStat send;
        TimingStat total;
        TimingStat endToEnd;
        TimingStat hash;
    };

    // 1 接続ぶんの送信ループ。切断したら戻る
    SessionEnd Run(Server& server, ScreenChannel& channel);
    void Logf(const char* fmt, ...);
    // tile_batch / hevc_frame を送り終えるたびに呼ぶ。接続で最初の 1 回だけ知らせる
    void NoteFrameSent();
    void Notify();
    static void AppendTiming(std::string* text, const char* name, const TimingStat& stat);

    const uint32_t screenId_;
    const bool multiScreen_;  // サーバーが 2 つ以上の画面を送る
    const std::unique_ptr<FrameSource> source_;
    const ServerConfig config_;
    const LogCallback log_;
    const StatsCallback stats_;
    EventCallback event_;

    std::thread thread_;
    SessionEnd sessionEnd_ = SessionEnd::kDisconnected;  // thread_ が書き、WaitSession が join 後に読む
    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> firstFrameSent_{false};
    std::atomic<bool> sessionFinished_{false};

    // 以下は接続ごとに Run の先頭で作り直す。thread_ だけが触る
    // 画面サイズはキャプチャ対象の解像度で決まり、接続中にも変わりうる
    TileGrid grid_;
    // HEVC 動画モード（--video hevc）。解像度が決まる最初の resize（config 送信）まで作らない。
    // 解像度ごとに作り直す（video_encoder.h は Init の再呼び出しを想定していないため）
    std::unique_ptr<VideoEncoder> videoEncoder_;
    VideoSession videoSession_;
    StatCounters stat_;
};

}  // namespace qvdp
