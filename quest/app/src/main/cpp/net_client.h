#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "display_timing.h"
#include "net_protocol.h"
#include "video_sync.h"

class VideoDecoder;

// QVDP v1（docs/protocol.md）の受信クライアント。
// 受信スレッドが TCP 接続・パケット解析・LZ4 展開までを行い、展開済みのタイルを保留キューに積む。
// レンダースレッドは TakeUpdate でキューを取り出し、swapchain イメージへ適用する。
//
// パケットの検証は net_protocol.{h,cpp} 側（OS 非依存・ホストでテストできる）にまとめてある。
// ここが持つのは接続・スレッド・キューと、検証に失敗したら接続を切るという方針だけ。
//
// 認証・暗号化は入れない。信頼できる LAN 内（将来は Tailscale 越し）のデバッグ・個人用途に限る。

// 適用待ちのタイル 1 枚。rgba は BGRA から RGBA へ、行順も GL のテクスチャ行順（下から上）へ直してある
struct NetTile {
    int x = 0;  // タイルインデックス（ピクセルではない）
    int y = 0;
    int width = 0;  // ピクセル。端のタイルは切り詰められる
    int height = 0;
    // このタイルを含むパケットを読み終えた時刻（steady_clock のマイクロ秒 = CLOCK_MONOTONIC）。遅延の統計用
    int64_t receivedMicros = 0;
    std::vector<uint8_t> rgba;
};

// レンダースレッドが 1 フレームぶんで受け取る更新。
// tiles のバッファは次の TakeUpdate で回収して使い回すので、呼び出し側は NetUpdate を使い回すこと
struct NetUpdate {
    uint64_t configSeq = 0;  // config の内容が変わるたびに増える。変わったら描画側の構成を作り直す
    qvdp::ScreenConfig config;
    std::vector<NetTile> tiles;
};

class NetClient {
public:
    // 受信スレッドを起動する。接続先は SetEndpoint で与えるまで空（無効）。
    // maxWidth / maxHeight は config の寸法検証に使う（0 なら net_protocol の上限だけを使う）。
    // 起動できなければ false を返し、以降 Available() も false になる
    bool Init(uint32_t maxWidth, uint32_t maxHeight);
    void Shutdown();

    // 受信スレッドが動いているか。false なら呼び出し側は静止画モードにフォールバックする
    bool Available() const { return available_; }

    // params のポーリングから呼ぶ。host が空なら切断し、変わったら繋ぎ直す
    void SetEndpoint(const std::string& host, int port);

    // 保留タイルを取り出す。config 未受信なら false。tiles は空のこともある。
    // update->tiles に残っているバッファは回収して使い回すので、同じ NetUpdate を渡し続けること
    bool TakeUpdate(NetUpdate* update);

    // 今知っている config を返す（TakeUpdate と違い保留タイルは消費しない）。config 未受信なら false。
    // レンダースレッドが動画デコーダの初期化・再初期化を判断するために使う
    bool GetConfig(qvdp::ScreenConfig* config);

    // アプリ復帰（FOCUSED 復帰）時に count=0 の resend_req（全画面再送）を要求する
    void RequestFullResend();

    // レンダースレッド（EGL コンテキストがカレント）から呼ぶ。decoder が config と同じ解像度で
    // 初期化済みなら hevc_frame をそこへ渡す。nullptr なら動画デコード能力なしを宣言する
    // （decoder が使えなくなった・destroy した・config の解像度と食い違う間はこちらを渡すこと）。
    // このポインタの寿命は呼び出し側（main.cpp）が管理し、次に別の値を渡すまで有効であること。
    //
    // videoMutex_ を保持したままポインタを差し替えるので、この呼び出しが返った時点で受信スレッドは
    // 古い decoder への QueueAccessUnit / Reset を進行中でない（呼び出し側は decoder(nullptr, 0, 0)
    // で差し替えた後に安全に Shutdown できる）。
    // decoder が非 null（新しく用意できた）なら、次に渡す isIdr=true を保証するため
    // videoSync_ を IDR 待ちに戻し keyframe_req を送る（受信スレッドで行う）
    void SetVideoDecoder(VideoDecoder* decoder, int width, int height);

    // debug.vellum.video の反映。false ならデコーダがあっても能力なしを宣言する（A/B 比較用）
    void SetVideoEnabled(bool enabled);

    // レンダースレッドからタイル適用の実測を渡す（統計ログ用）
    void ReportApply(size_t tiles, int64_t micros);
    // レンダースレッドから表示したタイルの遅延を渡す（統計ログ用）
    void ReportLatency(const NetLatency& latency);
    // レンダースレッドから毎フレームの predictedDisplayPeriod を渡す（統計ログのリフレッシュレート）
    void ReportDisplayPeriod(int64_t periodNs);

    // レンダースレッドから、デコード完了した動画フレーム 1 枚ぶんの受信→デコード完了の時間を渡す
    // （統計ログの dec / vfps 用）
    void ReportVideoFrame(int64_t decodeMicros);
    // レンダースレッドから表示した動画フレームの遅延を渡す（統計ログの vlatency_end / vlatency_display 用）
    void ReportVideoLatency(const NetLatency& latency);
    // レンダースレッド（DequeueOutputFrame）がデコーダのエラーを検出したときに呼ぶ。
    // 受信スレッドが IDR 待ちに戻り、keyframe_req（上限つき）で復旧を試みる
    void ReportVideoDecodeError();

    // 状態ログ用。いずれもレンダースレッドから呼べる
    const char* StatusText() const;
    bool Connected() const { return status_.load(std::memory_order_relaxed) == kConnected; }
    // 接続済みなら true と、その接続の相手（接続したときに SetEndpoint で渡されていた host / port）を返す。
    // LAN 探索で見つけた接続先につながったかどうか（保存するか）の判定に使う
    bool ConnectedEndpoint(std::string* host, int* port) const;
    uint64_t ReceivedTiles() const { return receivedTiles_.load(std::memory_order_relaxed); }
    uint64_t ResendRequests() const { return resendRequests_.load(std::memory_order_relaxed); }
    // 接続を試みた回数（最初の 1 回を含む）。相手が落ちていると 1 秒ごとに増える
    uint64_t ReconnectAttempts() const { return reconnectAttempts_.load(std::memory_order_relaxed); }
    // 状態表示（HUD）用。直近の切断理由（空なら理由なし）。接続に成功すると空へ戻る
    std::string LastError() const;

private:
    enum Status {
        kDisabled = 0,
        kConnecting,
        kConnected,
    };

    struct Endpoint {
        uint64_t seq = 0;
        std::string host;
        int port = 0;
    };

    // ParseTileBatch が展開したタイルを保留キューへ渡すための受け口
    class QueueSink : public qvdp::TileSink {
    public:
        explicit QueueSink(NetClient* owner) : owner_(owner) {}
        void OnTile(int tileX, int tileY, int width, int height, const uint8_t* bgra,
                    size_t bytes) override;

    private:
        NetClient* owner_;
    };

    void ThreadMain();
    Endpoint CurrentEndpoint() const;
    bool Connect(const Endpoint& endpoint);
    void Disconnect();
    // 接続が切れるか停止・接続先変更が起きるまでパケットを読み続ける
    void RunSession();
    // 停止要求か接続先の変更が入っていれば true
    bool Aborted() const;

    bool HandleConfig(const uint8_t* payload, size_t size);
    // 展開してキューに積んだら、このスレッドから batch_ack を返す（流量制御）
    bool HandleTileBatch(const uint8_t* payload, size_t size, uint8_t codec, uint16_t frameSeq);
    bool HandleTileHashes(const uint8_t* payload, size_t size);
    // ping を受けたら描画を待たずにこのスレッドから pong を返す
    bool HandlePing(const uint8_t* payload, size_t size, uint8_t codec);
    // ParseHevcFrame で検証し、video_sync の判定に従ってデコーダへ渡す（または捨てて keyframe_req）。
    // 投入が詰まっている間（背圧）は videoSync_ の計測で一定時間（kBackpressureTimeoutMicros）
    // までリトライし、それでも詰まっていればフレームを捨てて IDR 待ちに戻る（セッション停止中に
    // 受信スレッドの ping/pong・生存確認を長時間止めないため）。
    // 投入を試みた（成功・失敗・デコーダ未準備・タイムアウトのいずれか）直後に batch_ack を返す
    bool HandleHevcFrame(const qvdp::PacketHeader& header, const uint8_t* payload, size_t size);
    void PushTile(int tileX, int tileY, int width, int height, const uint8_t* bgra);

    // tiles はタイル番号（行優先）。空なら count=0（全画面再送）として送る
    bool SendResendRequest(const std::vector<uint32_t>& tiles);
    // レンダースレッドから積まれた全画面再送要求を送る。送信に失敗したら false
    bool FlushRequests();
    // capsDirty_ が立っていれば、今の config・デコーダの状態から求めた client_caps を送る
    // （前回送った値と同じなら送らない）。送信に失敗したら false
    bool SendClientCapsIfNeeded();
    // video_sync が許すなら keyframe_req を送る。送らなくてよい・送れた場合は true
    bool SendKeyframeReqIfAllowed();

    // 1 読み取り可能 / 0 待機継続 / -1 中断（停止・接続先変更・ソケットエラー）
    int WaitReadable();
    bool ReadExact(void* buffer, size_t size);
    bool SendExact(const void* buffer, size_t size);
    // poll を抜けさせる（接続先変更・停止・再送要求）
    void Wake();
    void DrainWake();
    // 接続先が変わるか停止するまで最大 timeoutMs 待つ
    void WaitIdle(int timeoutMs);
    void LogStats(bool reset);
    // 状態表示（HUD）用。直近の切断理由を記録する（受信スレッドから呼ぶ）
    void SetLastError(const std::string& text);

    std::thread thread_;
    bool available_ = false;
    std::atomic<bool> stop_{false};
    std::atomic<bool> fullResendRequested_{false};
    std::atomic<int> status_{kDisabled};
    std::atomic<uint64_t> endpointSeq_{0};

    mutable std::mutex endpointMutex_;
    std::string host_;
    int port_ = 0;

    uint32_t maxWidth_ = 0;
    uint32_t maxHeight_ = 0;

    // 受信スレッドだけが触る
    int socket_ = -1;
    int wakeFds_[2] = {-1, -1};
    uint64_t sessionSeq_ = 0;  // 今の接続を始めた時点の endpointSeq_
    uint64_t connectFailures_ = 0;
    qvdp::ScreenConfig config_;
    bool configValid_ = false;
    // タイルごとの FNV-1a 32bit（生の BGRA バイト列に対して）。
    // 到着時に計算する。展開後の BGRA は RGBA へ直した時点で捨てるので、
    // 5 秒ごとの照合まで遅らせるには BGRA の全画面コピーを別に持つ必要があり、かえって高くつく
    std::vector<uint32_t> tileHashes_;
    std::vector<uint8_t> tileValid_;  // まだ一度も受け取っていないタイルは 0
    std::vector<uint8_t> payload_;    // パケット payload の読み込みバッファ
    std::vector<uint8_t> scratch_;    // LZ4 展開先（タイル 1 枚ぶん）
    std::vector<uint32_t> hashScratch_;
    std::vector<uint8_t> sendScratch_;
    std::string error_;
    // いま処理しているパケットを読み終えた時刻。PushTile がタイルに付ける
    int64_t packetReceivedMicros_ = 0;

    // 動画モード（hevc_frame）。IDR 待ち・keyframe_req の送信間隔は受信スレッドだけが触るので
    // video_sync_ 自体は排他不要（VideoSync は非スレッドセーフ）
    VideoSync videoSync_;
    // 直前に ParseConfig できた config の flags。config == config_（画面構成が同じ）でも
    // flags だけ変わることがあるので、config_ の代わりにこれで変化を検知する
    uint16_t lastConfigFlags_ = 0;
    // client_caps を送り直すべきかどうか。config の変化・デコーダの状態変化のたびに立てる
    std::atomic<bool> capsDirty_{true};
    bool capsSentValid_ = false;
    bool configSeenThisSession_ = false;  // この接続で config を受けたか（受信スレッドだけが触る）
    uint32_t capsSentValue_ = 0;

    // レンダースレッドから渡される動画デコーダ。Init/Shutdown はレンダースレッド（EGL コンテキスト）が
    // 行うが、QueueAccessUnit と Reset は受信スレッドから呼ぶ。
    // videoMutex_ は「decoder の使用」（QueueAccessUnit・Reset の呼び出し区間そのもの）と
    // ポインタの差し替え（SetVideoDecoder）を排他する。受信スレッドは videoMutex_ を保持したまま
    // ポインタを読んで decoder を呼ぶので、SetVideoDecoder(nullptr, 0, 0) が返った時点で
    // 古い decoder は使用中でないことが保証される（呼び出し側はその後に安全に Shutdown できる）
    std::mutex videoMutex_;
    VideoDecoder* videoDecoder_ = nullptr;
    int videoDecoderWidth_ = 0;
    int videoDecoderHeight_ = 0;
    bool videoEnabled_ = true;  // debug.vellum.video（既定 1）

    // レンダースレッドが DequeueOutputFrame のエラーを検出したときに立てる。
    // 受信スレッドが FlushRequests で拾い、videoSync_ を IDR 待ちへ戻して keyframe_req を送る
    std::atomic<bool> videoDecodeErrorPending_{false};
    // SetVideoDecoder で非 null のデコーダが新たに登録されたときに立てる。
    // 受信スレッドが FlushRequests で拾い、videoSync_ を IDR 待ちへ戻して keyframe_req を送る
    // （新しいデコーダは次の入力が isIdr=true であることを前提とするため）
    std::atomic<bool> videoDecoderChangedPending_{false};

    // 保留タイルキュー。受信スレッドが積み、レンダースレッドが TakeUpdate で取り出す
    std::mutex queueMutex_;
    bool hasConfig_ = false;
    uint64_t configSeq_ = 0;
    qvdp::ScreenConfig queuedConfig_;
    std::vector<NetTile> pending_;
    std::vector<int32_t> pendingSlot_;  // タイル番号 -> pending_ の位置。-1 は保留なし
    std::vector<NetTile> tilePool_;     // 前フレームで返ってきたバッファ。確保を避けるために使い回す

    // 統計
    std::atomic<uint64_t> receivedTiles_{0};
    std::atomic<uint64_t> resendRequests_{0};
    std::atomic<uint64_t> reconnectAttempts_{0};
    std::atomic<uint64_t> appliedTiles_{0};
    std::atomic<uint64_t> applyMicros_{0};
    std::atomic<int64_t> displayPeriodNs_{0};
    std::mutex latencyMutex_;
    NetLatency latency_;
    // 動画（vfps / dec / vlatency_end / vlatency_display）。tile と同じ考え方で、
    // レンダースレッドが ReportVideoFrame / ReportVideoLatency で渡し、LogStats が集計する
    std::atomic<uint64_t> decodedVideoFrames_{0};
    std::atomic<int64_t> videoDecodeMicrosSum_{0};
    std::mutex videoLatencyMutex_;
    NetLatency videoLatency_;
    uint64_t statsTiles_ = 0;
    uint64_t statsBytes_ = 0;
    uint64_t statsPingBytes_ = 0;  // ping のぶん。ping だけの秒は「何も動いていない」とみなす
    uint64_t statsTileMicros_ = 0;  // 展開＋ハッシュ＋RGBA 変換にかけた時間
    uint64_t statsPongs_ = 0;
    uint64_t statsAcks_ = 0;  // 返した batch_ack の数
    // パケットを読み終えた時点でソケットに残っていた未読バイト数の最大。
    // 受信スレッドが追いつけずにカーネルのバッファへ溜まると、そのぶんがそのまま遅延になる
    uint64_t statsRxQueueMax_ = 0;
    int64_t nextStatsLogMs_ = 0;

    // 状態表示（HUD）用。receivedTiles_ 等と同じく受信スレッドが書き、レンダースレッドが読む
    mutable std::mutex lastErrorMutex_;
    std::string lastError_;

    // ConnectedEndpoint 用。受信スレッドが接続・切断のたびに書き、レンダースレッドが読む
    mutable std::mutex connectedMutex_;
    std::string connectedHost_;
    int connectedPort_ = 0;
};
