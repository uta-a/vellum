#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "display_timing.h"
#include "net_protocol.h"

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

    // アプリ復帰（FOCUSED 復帰）時に count=0 の resend_req（全画面再送）を要求する
    void RequestFullResend();

    // レンダースレッドからタイル適用の実測を渡す（統計ログ用）
    void ReportApply(size_t tiles, int64_t micros);
    // レンダースレッドから表示したタイルの遅延を渡す（統計ログ用）
    void ReportLatency(const NetLatency& latency);
    // レンダースレッドから毎フレームの predictedDisplayPeriod を渡す（統計ログのリフレッシュレート）
    void ReportDisplayPeriod(int64_t periodNs);

    // 状態ログ用。いずれもレンダースレッドから呼べる
    const char* StatusText() const;
    uint64_t ReceivedTiles() const { return receivedTiles_.load(std::memory_order_relaxed); }
    uint64_t ResendRequests() const { return resendRequests_.load(std::memory_order_relaxed); }
    // 接続を試みた回数（最初の 1 回を含む）。相手が落ちていると 1 秒ごとに増える
    uint64_t ReconnectAttempts() const { return reconnectAttempts_.load(std::memory_order_relaxed); }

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
    void PushTile(int tileX, int tileY, int width, int height, const uint8_t* bgra);

    // tiles はタイル番号（行優先）。空なら count=0（全画面再送）として送る
    bool SendResendRequest(const std::vector<uint32_t>& tiles);
    // レンダースレッドから積まれた全画面再送要求を送る。送信に失敗したら false
    bool FlushRequests();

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
};
