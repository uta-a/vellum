#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "display_timing.h"
#include "net_protocol.h"
#include "video_sync.h"

class VideoDecoder;

// QVDP v1（docs/protocol.md）の受信クライアント（フェーズ 9 複数画面対応・Phase D 音声拡張口付き）。
// 受信スレッドが TCP 接続・パケット解析・LZ4 展開までを行い、画面ごとの NetScreen に積む。
// レンダースレッドは ActiveScreens() / TakeUpdate(screenId) で各画面の更新を取り出す。

struct NetTile {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    int64_t receivedMicros = 0;
    std::vector<uint8_t> rgba;
};

struct NetUpdate {
    uint64_t configSeq = 0;
    qvdp::ScreenConfig config;
    std::vector<NetTile> tiles;
};

class NetClient {
public:
    using AudioPacketCallback =
        std::function<void(uint16_t seq, uint32_t sampleRate, uint8_t channels,
                           const uint8_t* pcmBytes, size_t pcmLen)>;

    bool Init(uint32_t maxWidth, uint32_t maxHeight, int maxScreens = qvdp::kMaxScreens);
    void Shutdown();

    bool Available() const { return available_; }

    void SetEndpoint(const std::string& host, int port);

    // 音声パケット（type=11 audio_frame、フェーズ 10）の受信コールバック（Init 前または切断中に設定）
    void SetAudioCallback(AudioPacketCallback callback);

    // 現在アクティブな画面一覧（単一画面時は screen 0 のみ。複数画面時は screen_list の順）
    std::vector<qvdp::ScreenListEntry> ActiveScreens() const;

    bool TakeUpdate(NetUpdate* update, uint32_t screenId = 0);
    bool GetConfig(qvdp::ScreenConfig* config, uint32_t screenId = 0);

    void RequestFullResend();

    void SetVideoDecoder(VideoDecoder* decoder, int width, int height, uint32_t screenId = 0);
    void SetVideoEnabled(bool enabled);

    void ReportApply(size_t tiles, int64_t micros);
    void ReportLatency(const NetLatency& latency);
    void ReportDisplayPeriod(int64_t periodNs);

    void ReportVideoFrame(int64_t decodeMicros);
    void ReportVideoLatency(const NetLatency& latency);
    void ReportVideoDecodeError(uint32_t screenId = 0);

    const char* StatusText() const;
    bool Connected() const { return status_.load(std::memory_order_relaxed) == kConnected; }
    bool ConnectedEndpoint(std::string* host, int* port) const;
    uint64_t ReceivedTiles() const { return receivedTiles_.load(std::memory_order_relaxed); }
    uint64_t ResendRequests() const { return resendRequests_.load(std::memory_order_relaxed); }
    uint64_t ReconnectAttempts() const { return reconnectAttempts_.load(std::memory_order_relaxed); }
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

    struct NetScreen {
        explicit NetScreen(uint32_t id) : screenId(id) {}

        const uint32_t screenId;

        // 受信スレッド専用状態
        qvdp::ScreenConfig config;
        bool configValid = false;
        std::vector<uint32_t> tileHashes;
        std::vector<uint8_t> tileValid;
        std::vector<uint8_t> scratch;
        VideoSync videoSync;
        uint16_t lastConfigFlags = 0;
        std::atomic<bool> capsDirty{true};
        bool capsSentValid = false;
        bool configSeenThisSession = false;
        uint32_t capsSentValue = 0;

        // 動画デコーダ（videoMutex で保護）
        std::mutex videoMutex;
        VideoDecoder* videoDecoder = nullptr;
        int videoDecoderWidth = 0;
        int videoDecoderHeight = 0;
        std::atomic<bool> videoDecodeErrorPending{false};
        std::atomic<bool> videoDecoderChangedPending{false};

        // 保留タイルキュー（queueMutex で保護）
        std::mutex queueMutex;
        bool hasConfig = false;
        uint64_t configSeq = 0;
        qvdp::ScreenConfig queuedConfig;
        std::vector<NetTile> pending;
        std::vector<int32_t> pendingSlot;
        std::vector<NetTile> tilePool;
    };

    class QueueSink : public qvdp::TileSink {
    public:
        QueueSink(NetClient* owner, NetScreen* screen) : owner_(owner), screen_(screen) {}
        void OnTile(int tileX, int tileY, int width, int height, const uint8_t* bgra,
                    size_t bytes) override;

    private:
        NetClient* owner_;
        NetScreen* screen_;
    };

    std::shared_ptr<NetScreen> FindScreen(uint32_t screenId) const;
    std::shared_ptr<NetScreen> GetOrCreateScreen(uint32_t screenId);

    void ThreadMain();
    Endpoint CurrentEndpoint() const;
    bool Connect(const Endpoint& endpoint);
    void Disconnect();
    void RunSession();
    bool Aborted() const;

    bool HandleScreenList(const uint8_t* payload, size_t size);
    bool HandleConfig(NetScreen& screen, const uint8_t* payload, size_t size);
    bool HandleTileBatch(NetScreen& screen, const uint8_t* payload, size_t size, uint8_t codec,
                         uint16_t frameSeq);
    bool HandleTileHashes(NetScreen& screen, const uint8_t* payload, size_t size);
    bool HandlePing(const uint8_t* payload, size_t size, uint8_t codec);
    bool HandleHevcFrame(NetScreen& screen, const qvdp::PacketHeader& header,
                         const uint8_t* payload, size_t size);
    bool HandleAudioFrame(const qvdp::PacketHeader& header, const uint8_t* payload, size_t size);
    void PushTile(NetScreen& screen, int tileX, int tileY, int width, int height,
                  const uint8_t* bgra);

    bool SendResendRequest(NetScreen& screen, const std::vector<uint32_t>& tiles);
    bool FlushRequests();
    bool SendClientCapsIfNeeded(NetScreen& screen);
    bool SendKeyframeReqIfAllowed(NetScreen& screen);

    int WaitReadable();
    bool ReadExact(void* buffer, size_t size);
    bool SendExact(const void* buffer, size_t size);
    void Wake();
    void DrainWake();
    void WaitIdle(int timeoutMs);
    void LogStats(bool reset);
    void SetLastError(const std::string& text);

    std::thread thread_;
    bool available_ = false;
    std::atomic<bool> stop_{false};
    std::atomic<bool> fullResendRequested_{false};
    std::atomic<int> status_{kDisabled};
    std::atomic<uint64_t> endpointSeq_{0};
    std::atomic<bool> videoEnabled_{true};

    mutable std::mutex endpointMutex_;
    std::string host_;
    int port_ = 0;

    uint32_t maxWidth_ = 0;
    uint32_t maxHeight_ = 0;
    int maxScreens_ = qvdp::kMaxScreens;

    // 画面ごとの状態（screensMutex_ で保護、要素は shared_ptr で安全に共有）
    mutable std::mutex screensMutex_;
    std::map<uint32_t, std::shared_ptr<NetScreen>> screens_;
    std::vector<qvdp::ScreenListEntry> activeScreens_;

    // 音声コールバック（audioMutex_ で保護）
    std::mutex audioMutex_;
    AudioPacketCallback audioCallback_;

    // 受信スレッド専用
    int socket_ = -1;
    int wakeFds_[2] = {-1, -1};
    uint64_t sessionSeq_ = 0;
    uint64_t connectFailures_ = 0;
    bool multiScreenActive_ = false;
    std::vector<uint32_t> activeScreenIds_;  // 受信スレッド側の許可 screen_id 一覧
    std::vector<uint8_t> payload_;
    std::vector<uint32_t> hashScratch_;
    std::vector<uint8_t> sendScratch_;
    std::string error_;
    int64_t packetReceivedMicros_ = 0;

    // 統計
    std::atomic<uint64_t> receivedTiles_{0};
    std::atomic<uint64_t> resendRequests_{0};
    std::atomic<uint64_t> reconnectAttempts_{0};
    std::atomic<uint64_t> appliedTiles_{0};
    std::atomic<uint64_t> applyMicros_{0};
    std::atomic<int64_t> displayPeriodNs_{0};
    std::mutex latencyMutex_;
    NetLatency latency_;
    std::atomic<uint64_t> decodedVideoFrames_{0};
    std::atomic<int64_t> videoDecodeMicrosSum_{0};
    std::mutex videoLatencyMutex_;
    NetLatency videoLatency_;
    uint64_t statsTiles_ = 0;
    uint64_t statsBytes_ = 0;
    uint64_t statsPingBytes_ = 0;
    uint64_t statsTileMicros_ = 0;
    uint64_t statsPongs_ = 0;
    uint64_t statsAcks_ = 0;
    uint64_t statsRxQueueMax_ = 0;
    int64_t nextStatsLogMs_ = 0;

    mutable std::mutex lastErrorMutex_;
    std::string lastError_;

    mutable std::mutex connectedMutex_;
    std::string connectedHost_;
    int connectedPort_ = 0;
};
