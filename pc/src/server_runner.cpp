#include "server_runner.h"

// windows.h の min/max マクロが std::min とぶつかるので止める
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <timeapi.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "address.h"
#include "discovery_responder.h"
#include "encoder.h"
#include "protocol.h"
#include "tiles.h"
#include "video_encoder.h"
#include "video_session.h"

// main.cpp にあった、実モニタのキャプチャ・連番 PNG・合成パターンのいずれかを画面内容として
// QVDP v1（docs/protocol.md）で送るサーバー本体（待ち受け〜RunSession）のライブラリ化。
// CLI（pc/src/main.cpp）と GUI（pc/gui）の両方から使う。printf は Logf/Errorf に置き換えて
// あるが、CLI 側がそれぞれ stdout/stderr にそのまま出すコールバックを渡すので、
// CLI の出力そのものは変わらない。

namespace qvdp {

namespace {

using Clock = std::chrono::steady_clock;

constexpr auto kHashInterval = std::chrono::seconds(5);  // tile_hashes の間隔
constexpr auto kIdleThreshold = std::chrono::seconds(3);
constexpr auto kStatInterval = std::chrono::seconds(1);
constexpr auto kPingInterval = std::chrono::seconds(1);  // 遅延計測の ping の間隔
// --video hevc で接続直後に client_caps を待つ上限
constexpr auto kClientCapsWait = std::chrono::seconds(1);
// resend_req に応える間隔の下限
constexpr auto kResendInterval = std::chrono::milliseconds(10);
// 流量制御で見送ったまま、これだけ batch_ack が 1 つも届かなければ警告を出す（切断はしない）
constexpr auto kAckStallWarning = std::chrono::seconds(5);

// キャプチャで送る画面の上限。Quest 側の config 検証（net_protocol.h の kMaxDimension と
// kMaxPixels）に合わせる
constexpr int kMaxCaptureSize = 8192;
constexpr int64_t kMaxCapturePixels = 16ll * 1024 * 1024;

bool BeginTimerResolution() { return timeBeginPeriod(1) == TIMERR_NOERROR; }
void EndTimerResolution() { timeEndPeriod(1); }

// 統計 1 行ぶんの所要時間（ミリ秒）の集計。平均と最大を出す
struct TimingStat {
    size_t count = 0;
    double totalMs = 0.0;
    double maxMs = 0.0;

    void Add(Clock::duration elapsed) {
        const double ms = std::chrono::duration<double, std::milli>(elapsed).count();
        ++count;
        totalMs += ms;
        maxMs = std::max(maxMs, ms);
    }
};

// " name=平均(max 最大)" を足す。1 件もなければ " name=-"
void AppendTiming(std::string* text, const char* name, const TimingStat& stat) {
    char part[64];
    if (stat.count == 0) {
        std::snprintf(part, sizeof(part), " %s=-", name);
    } else {
        std::snprintf(part, sizeof(part), " %s=%.2f(max %.2f)", name,
                      stat.totalMs / static_cast<double>(stat.count), stat.maxMs);
    }
    *text += part;
}

// tile_hashes を送る直前に、溜まった印（stale）のタイルだけハッシュを計算し直して印を消す
void RefreshStaleHashes(const std::vector<uint8_t>& frame, const TileGrid& grid,
                        std::vector<uint8_t>* stale, std::vector<uint32_t>* hashes) {
    HashMarkedTiles(frame, grid, *stale, hashes);
    std::fill(stale->begin(), stale->end(), static_cast<uint8_t>(0));
}

// 最後に送った画面（previousFrame）が今の grid のものか
bool HasSentScreen(const std::vector<uint8_t>& previousFrame, const TileGrid& grid) {
    return !previousFrame.empty() &&
           previousFrame.size() ==
               static_cast<size_t>(grid.width) * static_cast<size_t>(grid.height) * 4;
}

std::vector<uint8_t> MakeConfig(const TileGrid& grid, uint16_t frameSeq, uint16_t flags = 0) {
    return BuildConfig(static_cast<uint16_t>(grid.width), static_cast<uint16_t>(grid.height),
                       static_cast<uint16_t>(grid.tileSize), static_cast<uint16_t>(grid.tilesX),
                       static_cast<uint16_t>(grid.tilesY), frameSeq, flags);
}

std::string FormatV(const char* fmt, va_list args) {
    va_list copy;
    va_copy(copy, args);
    const int len = std::vsnprintf(nullptr, 0, fmt, copy);
    va_end(copy);
    if (len <= 0) {
        return std::string();
    }
    std::string result(static_cast<size_t>(len), '\0');
    std::vsnprintf(result.data(), result.size() + 1, fmt, args);
    return result;
}

}  // namespace

ServerRunner::ServerRunner() = default;

ServerRunner::~ServerRunner() { Stop(); }

void ServerRunner::SetLogCallback(LogCallback callback) {
    std::lock_guard<std::mutex> lock(logMutex_);
    logCallback_ = std::move(callback);
}

void ServerRunner::SetErrorCallback(LogCallback callback) {
    std::lock_guard<std::mutex> lock(logMutex_);
    errorCallback_ = std::move(callback);
}

void ServerRunner::EmitLog(const std::string& line) {
    LogCallback callback;
    {
        std::lock_guard<std::mutex> lock(logMutex_);
        callback = logCallback_;
    }
    if (callback) {
        callback(line);
    }
}

void ServerRunner::Logf(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    const std::string line = FormatV(fmt, args);
    va_end(args);
    EmitLog(line);
}

void ServerRunner::Errorf(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    const std::string line = FormatV(fmt, args);
    va_end(args);
    LogCallback callback;
    {
        std::lock_guard<std::mutex> lock(logMutex_);
        callback = errorCallback_;
    }
    if (callback) {
        callback(line);
    }
}

void ServerRunner::UpdateStats(const std::function<void(ServerRunnerStats&)>& mutator) {
    std::lock_guard<std::mutex> lock(statsMutex_);
    mutator(stats_);
}

ServerRunnerStats ServerRunner::GetStats() const {
    std::lock_guard<std::mutex> lock(statsMutex_);
    return stats_;
}

bool ServerRunner::Start(const ServerConfig& config, std::string* error) {
    if (running_.load() || thread_.joinable()) {
        *error = "server is already running";
        return false;
    }
    stopRequested_.store(false);
    failed_.store(false);
    UpdateStats([](ServerRunnerStats& s) { s = ServerRunnerStats(); });

    // プロセスのタイマー分解能を 1ms にする。既定（約 15.6ms）のままだと、fps の上限や --fps の
    // 周期の sleep_until が最大 15ms ほど寝過ごし、届いたフレームの処理がそのぶん遅れる（実測）
    timerResolutionActive_ = BeginTimerResolution();

    if (config.captureMonitor >= 0) {
        CaptureLimits limits;
        limits.maxDimension = kMaxCaptureSize;
        limits.maxPixels = kMaxCapturePixels;
        source_ = OpenCaptureSource(config.captureMonitor, config.captureCursor,
                                    config.dirtyRegions, limits, error);
        if (source_ == nullptr) {
            if (timerResolutionActive_) {
                EndTimerResolution();
                timerResolutionActive_ = false;
            }
            return false;
        }
        Logf("source: capture monitor %d%s\n", config.captureMonitor,
             config.captureCursor ? "" : " (no cursor)");
    } else if (!config.dir.empty()) {
        source_ = OpenDirectorySource(config.dir, config.width, config.height, error);
        if (source_ == nullptr) {
            if (timerResolutionActive_) {
                EndTimerResolution();
                timerResolutionActive_ = false;
            }
            return false;
        }
        Logf("source: %s\n", config.dir.c_str());
    } else {
        source_ = OpenSyntheticSource(config.width, config.height, config.scenario);
        Logf("source: synthetic (%s)\n", SyntheticScenarioName(config.scenario));
    }

    const TileGrid grid = MakeTileGrid(source_->Width(), source_->Height());

    char fpsText[48];
    if (!source_->FrameDriven()) {
        std::snprintf(fpsText, sizeof(fpsText), "fps=%.1f", config.fps);
    } else {
        std::snprintf(fpsText, sizeof(fpsText), "on frame arrival (max %.1f fps)",
                      config.fpsSpecified ? config.fps : kDefaultCaptureMaxFps);
    }
    Logf("screen: %dx%d tiles=%dx%d (%d) %s\n", grid.width, grid.height, grid.tilesX,
         grid.tilesY, grid.TileCount(), fpsText);

    // --video hevc: 起動時にこの解像度でエンコーダを作れるか確かめ、結果を 1 行出す
    // （実際に使うインスタンスは RunSession が解像度ごとに作り直す。ここでは疎通確認だけ）
    if (config.video == VideoMode::kHevc) {
        VideoEncoder probeEncoder;
        std::string videoError;
        const bool frameDriven = source_->FrameDriven();
        const double probeFpsD =
            frameDriven && !config.fpsSpecified ? kDefaultCaptureMaxFps : config.fps;
        const int probeFps = std::max(1, static_cast<int>(std::lround(probeFpsD)));
        if (probeEncoder.Init(grid.width, grid.height, probeFps, config.videoBitrateMbps,
                              &videoError)) {
            Logf("video: HEVC encoder available (%dx%d, usage=%s, bitrate=%dMbps)\n", grid.width,
                 grid.height, probeEncoder.UsageName().c_str(), config.videoBitrateMbps);
        } else {
            Logf(
                "video: HEVC encoder init failed (%s); vellum-server will fall back to "
                "lossless tile_batch only\n",
                videoError.c_str());
        }
    }

    server_ = std::make_unique<Server>();
    server_->SetLogCallback([this](const std::string& line) { EmitLog(line); });
    if (!server_->Start(config.port, config.bindAddress, grid, error)) {
        server_.reset();
        source_.reset();
        if (timerResolutionActive_) {
            EndTimerResolution();
            timerResolutionActive_ = false;
        }
        return false;
    }
    // フレームの到着を待っている間に再送要求・batch_ack・切断があったら、次のフレームを待たずに
    // 起きる
    FrameSource* const waiter = source_.get();
    server_->SetWakeNotifier([waiter] { waiter->Wake(); });
    Logf("listening on %s:%u (Ctrl+C to stop)\n", config.bindAddress.c_str(),
         static_cast<unsigned>(config.port));
    // QVDP は平文で認証もない（docs/protocol.md の信頼境界）。ループバック以外に出すときは
    // 同じネットワークの誰でも画面を見られるので、はっきり出しておく
    if (!IsLoopbackAddress(config.bindAddress)) {
        Logf("WARNING: serving the screen without authentication or encryption on %s:%u\n",
             config.bindAddress.c_str(), static_cast<unsigned>(config.port));
        // LAN 探索の問い合わせに答える（USB の既定＝ループバックでは待ち受けない）。
        // 待ち受けられなくても画面の配信は続ける（Quest 側で接続先を指定すればつながる）
        DiscoveryResponderOptions discoveryOptions;
        discoveryOptions.bindAddress = config.bindAddress;
        discoveryOptions.tcpPort = config.port;
        discoveryOptions.serverName = LocalComputerName();
        discovery_ = std::make_unique<DiscoveryResponder>();
        discovery_->SetErrorCallback([this](const std::string& line) { Errorf("%s", line.c_str()); });
        std::string discoveryError;
        if (discovery_->Start(discoveryOptions, &discoveryError)) {
            Logf("discovery: answering on %s:%u\n", config.bindAddress.c_str(),
                 static_cast<unsigned>(discovery_->BoundPort()));
        } else {
            Errorf("discovery: cannot listen on %s:%u (%s); LAN discovery is disabled\n",
                   config.bindAddress.c_str(), static_cast<unsigned>(kDiscoveryPort),
                   discoveryError.c_str());
            discovery_.reset();
        }
    }

    running_.store(true);
    UpdateStats([](ServerRunnerStats& s) { s.running = true; });
    thread_ = std::thread([this, config] { ThreadMain(config); });
    return true;
}

void ServerRunner::ThreadMain(ServerConfig config) {
    while (!stopRequested_.load()) {
        std::string acceptError;
        const AcceptResult result = server_->WaitForClient(&acceptError);
        if (stopRequested_.load() || result == AcceptResult::kStopped) {
            break;  // Stop() が accept のポーリングを割り込ませた
        }
        if (result == AcceptResult::kFatal) {
            Errorf("%s\n", acceptError.c_str());
            failed_.store(true);
            break;
        }
        if (result == AcceptResult::kRetry) {
            // 繋ぐ直前に切られた、資源が一時的に足りない等。listen は生きているので待ち直す
            Errorf("%s; retrying\n", acceptError.c_str());
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            continue;
        }
        UpdateStats([](ServerRunnerStats& s) { s.connected = true; });
        const SessionEnd end = RunSession(*server_, *source_, config);
        server_->Disconnect();
        UpdateStats([](ServerRunnerStats& s) {
            s.connected = false;
            s.mode.clear();
            s.idle = false;
        });
        if (end == SessionEnd::kSourceFailed) {
            failed_.store(true);
            break;
        }
        Logf("client disconnected; waiting for the next one\n");
    }
    // ループを抜けたら、所有スレッド（このスレッド）でソケットを閉じる。Stop() は別スレッドから
    // 呼ばれても shutdown だけで closesocket はしない（ハンドル再利用での誤送信を避けるため）
    if (server_) {
        server_->Disconnect();
        server_->CloseListenSocket();
    }
    // サーバーが止まったら探索にも答えない（join と破棄は Stop()/Join() が行う）
    if (discovery_) {
        discovery_->RequestStop();
    }
    UpdateStats([this](ServerRunnerStats& s) {
        s.running = false;
        s.connected = false;
        s.sourceFailed = failed_.load();
    });
    running_.store(false);
}

int ServerRunner::Join() {
    if (thread_.joinable()) {
        thread_.join();
    }
    StopDiscovery();
    running_.store(false);
    if (timerResolutionActive_) {
        EndTimerResolution();
        timerResolutionActive_ = false;
    }
    return failed_.load() ? 1 : 0;
}

void ServerRunner::StopDiscovery() {
    if (discovery_) {
        discovery_->Stop();
        discovery_.reset();
    }
}

void ServerRunner::Stop() {
    if (!thread_.joinable()) {
        return;
    }
    stopRequested_.store(true);
    if (source_) {
        // RunSession が接続中ならこれで起こし、次の周回の stopRequested_ チェックで速やかに抜ける
        source_->Wake();
    }
    if (server_) {
        // WaitForClient の accept ポーリングを止め、接続中なら shutdown で送受信を起こす。
        // ソケットの実際のクローズは行わない（所有スレッドである ThreadMain がループを
        // 抜けたときに Disconnect()/CloseListenSocket() で行う）
        server_->Stop();
    }
    thread_.join();
    StopDiscovery();
    running_.store(false);
    server_.reset();
    source_.reset();
    if (timerResolutionActive_) {
        EndTimerResolution();
        timerResolutionActive_ = false;
    }
}

// 1 クライアントぶんの送信ループ。切断したら戻る
SessionEnd ServerRunner::RunSession(Server& server, FrameSource& source,
                                    const ServerConfig& config) {
    // キャプチャはフレームが届いたら直ちに処理する（fps は上限。--fps がなければ
    // kDefaultCaptureMaxFps）。合成パターンと連番 PNG は --fps の周期で回す
    const bool frameDriven = source.FrameDriven();
    const double fps = frameDriven && !config.fpsSpecified ? kDefaultCaptureMaxFps : config.fps;
    const auto period =
        std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.0 / fps));

    uint16_t frameSeq = 0;
    int frameIndex = 0;
    bool keyframe = true;  // 接続直後は全タイル
    // 最後に送った画面と、そのタイルハッシュ（tile_hashes で送る）。差分は previousFrame との
    // memcmp で決める。ハッシュは変化したタイルに hashStale の印を溜めておき、tile_hashes を
    // 送る直前にだけ計算し直す
    std::vector<uint8_t> previousFrame;
    std::vector<uint32_t> hashes;
    std::vector<uint8_t> hashStale;
    // 流量制御で送りを見送っている間は previousFrame を更新しない。見送った間に変わりうる
    // タイルは pending に溜める
    PendingChanges pending;
    std::vector<uint8_t> changed;
    std::vector<PixelRect> dirtyRects;
    std::vector<uint8_t> marks;
    std::vector<TileIndex> tiles;

    // 画面サイズはキャプチャ対象の解像度で決まり、接続中にも変わりうる。
    // config は最初のフレームで送る（ソースが送れる状態になるまでは送らない）
    TileGrid grid;
    bool configSent = false;
    // 最後にログに出した「送れない理由」。同じ理由を毎フレーム出さない
    std::string unavailableReason;
    // 動画モードでの直前のエンコード失敗理由。同じ理由を毎フレーム出さない
    std::string lastVideoEncodeError;

    // HEVC 動画モード（--video hevc、フェーズ4 段階1）。videoEncoder は解像度が決まる
    // 最初の resize（config 送信）まで作らない。エンコーダは解像度ごとに作り直す
    // （video_encoder.h は Init の再呼び出しを想定していないため、新しいインスタンスに差し替える）
    std::unique_ptr<VideoEncoder> videoEncoder;
    VideoSession videoSession;
    bool wasInVideoMode = false;
    // ソースが GPU テクスチャを直接渡せる（CaptureSource）なら、そのデバイスで VideoEncoder を
    // 初期化し、CPU への読み戻しをしない（フェーズ5）。合成パターン・連番 PNG は対応しないので
    // 従来どおり CPU の BGRA を Encode() に渡す
    const bool useGpuEncode = config.video == VideoMode::kHevc && source.GpuDevice() != nullptr;
    // useGpuEncode のとき、videoEncoder が今使っているデバイスの世代（source.GpuDeviceGeneration()）。
    // デバイスロスト復帰でソースのデバイスが作り直されたら、videoEncoder も作り直す
    uint64_t videoDeviceGeneration = 0;
    // videoEncoder を (作り直して) 初期化する。成功したら videoDeviceGeneration を今のソースの
    // デバイス世代に合わせる。失敗したら videoEncoder を空にして false を返す
    // （videoSession.SetSupported(false) は呼び出し側の責任）
    auto initVideoEncoder = [&](std::string* initError) -> bool {
        videoEncoder = std::make_unique<VideoEncoder>();
        const int encoderFps = std::max(1, static_cast<int>(std::lround(fps)));
        ID3D11Device* const gpuDevice = useGpuEncode ? source.GpuDevice() : nullptr;
        if (!videoEncoder->Init(grid.width, grid.height, encoderFps, config.videoBitrateMbps,
                                initError, gpuDevice)) {
            videoEncoder.reset();
            return false;
        }
        videoDeviceGeneration = source.GpuDeviceGeneration();
        return true;
    };

    const Clock::time_point start = Clock::now();
    Clock::time_point nextFrame = start;
    Clock::time_point lastHashes = start;
    Clock::time_point lastChange = start;
    Clock::time_point lastStat = start;
    Clock::time_point lastPing = start - kPingInterval;  // config の直後に 1 回目を送る
    Clock::time_point capsWaitUntil = start;  // client_caps を待つ期限（最初の config を送ったときに決める）
    Clock::time_point lastResend = start - kResendInterval;
    // kResendInterval の間隔待ちで再送要求を取り出さなかった。次の起床時刻に含める
    bool resendDeferred = false;
    // 流量制御で見送り始めた時刻と、そのときまでに受けた batch_ack の数。ack が進めば数え直す。
    // kAckStallWarning のあいだ進まなければ、この接続で 1 回だけ警告する
    bool ackStallTracking = false;
    uint64_t ackStallCount = 0;
    Clock::time_point ackStallSince = start;
    bool ackStallWarned = false;

    size_t statFrames = 0;
    size_t statChangedTiles = 0;
    size_t statRawBytes = 0;
    size_t statEncodedBytes = 0;
    size_t statPacketBytes = 0;
    // 流量制御で tile_batch（動画モードなら hevc_frame）を見送ったフレームの数
    // （画面が更新されたのに送らなかった周回）
    size_t statSkippedFrames = 0;
    // 動画モードで送った hevc_frame のうち IDR だった数（1 秒ごとに数え直す）
    size_t statIdrCount = 0;
    // この 1 秒に hevc_frame を送ったか（mode= の表示に使う。動画モードの出入りが 1 秒の
    // 途中で起きても、その 1 秒に動画を送っていれば mode=video と出す）
    size_t statVideoFrames = 0;
    // 遅延の内訳
    TimingStat statCaptureLatency;
    TimingStat statWait;
    TimingStat statDiff;
    TimingStat statEncode;
    TimingStat statSend;
    TimingStat statTotal;
    TimingStat statEndToEnd;
    TimingStat statHash;

    while (server.Connected() && !stopRequested_.load()) {
        // 上限の fps を超えないよう、前にフレームを処理してから 1 周期は空ける
        std::this_thread::sleep_until(nextFrame);
        if (frameDriven) {
            // フレームが届くまで待つ。tile_hashes・統計・ping（config の後だけ）・後回しにした
            // 再送要求の時刻には起きる。再送要求の到着、batch_ack で未確認のフレームが片付いたとき、
            // 切断・停止要求は受信スレッド・Stop() が Wake で起こす
            Clock::time_point deadline =
                std::min(lastHashes + kHashInterval, lastStat + kStatInterval);
            if (configSent) {
                deadline = std::min(deadline, lastPing + kPingInterval);
            }
            if (resendDeferred) {
                deadline = std::min(deadline, lastResend + kResendInterval);
            }
            if (configSent && videoSession.WaitingForCaps()) {
                deadline = std::min(deadline, capsWaitUntil);
            }
            source.WaitForFrame(deadline);
        }
        if (stopRequested_.load()) {
            break;
        }
        const Clock::time_point now = Clock::now();
        if (!frameDriven) {
            nextFrame += period;
            // 遅れたぶんを取り返そうとして詰めて送らない
            if (nextFrame < now) {
                nextFrame = now;
            }
        }

        // 遅延計測の ping。config の前に送ると、クライアントは画面より先に未知の型を受けることになる。
        // 8 バイトなので、タイルの送信より先に出しても待たせない
        if (configSent && now - lastPing >= kPingInterval) {
            lastPing = now;
            if (!server.SendPing(frameSeq)) {
                return SessionEnd::kDisconnected;
            }
        }

        // HEVC 動画モードの交渉（docs/protocol.md）。client_caps / keyframe_req は毎周回取り出す
        // （count=0 の resend_req は動画モード中の扱いを後で決めるので、ここでは見ない）。
        // config の flags bit0 を立てていない（videoSession.Supported() が false）ときは
        // OnClientCaps/RequestKeyframe 側で無視される（互換性）
        // Supported() になる前（最初の config を送る前）に届いた client_caps は取り出さずに残し、
        // エンコーダを作って flags bit0 を立てた後の周回で反映する。
        // source.Frame() より先に行う: videoSession.InVideoMode() が変わるこの周回のうちに
        // source.SetVideoMode() へ反映し、モード切替の直後のフレームで古い CPU/GPU の内容を
        // 使わないようにするため
        bool hevcCapable = false;
        if (videoSession.Supported() && server.TakeClientCapsChange(&hevcCapable)) {
            videoSession.OnClientCaps(hevcCapable);
        }
        if (server.TakeKeyframeRequested()) {
            videoSession.RequestKeyframe();
        }
        if (wasInVideoMode && !videoSession.InVideoMode()) {
            // 動画モードを抜けた（client_caps=0、またはエンコーダの再初期化失敗）。previousFrame は
            // 動画モード中に更新していないので、リファインの全タイル送信で作り直す
            previousFrame.clear();
            hashStale.assign(static_cast<size_t>(grid.TileCount()), 1);
            pending.Reset();
        }
        wasInVideoMode = videoSession.InVideoMode();
        if (videoSession.NeedsFullLosslessSend()) {
            // 動画モードへ入る前の可逆キーフレーム、または動画モードを抜けた後のリファイン
            keyframe = true;
        }

        source.SetVideoMode(videoSession.InVideoMode());
        const std::vector<uint8_t>& frame = source.Frame(frameIndex++);

        const SourceState state = source.State();
        if (state == SourceState::kFailed) {
            Logf("%s\n", source.StateReason().c_str());
            return SessionEnd::kSourceFailed;
        }
        if (state == SourceState::kUnavailable) {
            // モニタが外れた、画面サイズが Quest の上限を超えた等。config と tile_batch は送らない。
            // config を送った後なら、Quest が持っている最後の画面のハッシュで生存確認だけ続ける
            // （止めると 15 秒で切断される）。再送要求は溜めておき、送れるようになってから応える
            const std::string reason = source.StateReason();
            if (reason != unavailableReason) {
                Logf("screen unavailable: %s; not sending tiles\n", reason.c_str());
                unavailableReason = reason;
            }
            // config を送る前でも時刻は進める（WaitForFrame の起床時刻が過去のまま空回りしない）
            if (now - lastHashes >= kHashInterval) {
                lastHashes = now;
                if (configSent && !videoSession.InVideoMode() && !videoSession.NeedsRefine() &&
                    HasSentScreen(previousFrame, grid)) {
                    RefreshStaleHashes(previousFrame, grid, &hashStale, &hashes);
                    if (!server.Send(BuildTileHashes(hashes, frameSeq))) {
                        return SessionEnd::kDisconnected;
                    }
                }
            }
            lastStat = now;  // 統計は出さない。止まっている間を統計に混ぜない
            resendDeferred = false;  // 再送要求は送れるようになってから応える
            continue;
        }
        if (!unavailableReason.empty()) {
            Logf("screen available again\n");
            unavailableReason.clear();
            lastStat = now;  // 止まっていた間を統計に混ぜない
        }

        // 最初のフレームか、解像度が変わった。config を送ってから全タイルを送る
        // （Quest は内容の違う config を受けるとスワップチェーンとタイル管理を作り直す）
        bool resized = false;
        if (!configSent || source.Width() != grid.width || source.Height() != grid.height) {
            grid = MakeTileGrid(source.Width(), source.Height());
            server.SetGrid(grid);
            if (configSent) {
                Logf("screen resized: %dx%d tiles=%dx%d (%d)\n", grid.width, grid.height,
                     grid.tilesX, grid.tilesY, grid.TileCount());
            }

            // --video hevc: この解像度でエンコーダを作る（作り直す）。video_encoder.h は Init の
            // 再呼び出しを想定していないので、新しいインスタンスに差し替える。失敗したら理由を
            // 1 行出し、このセッションでは以後可逆差分だけで動く（config の flags bit0 は立てない）
            if (config.video == VideoMode::kHevc) {
                std::string videoError;
                if (initVideoEncoder(&videoError)) {
                    videoSession.SetSupported(true);
                    Logf("video: HEVC encoder ready (%dx%d, usage=%s, bitrate=%dMbps%s)\n",
                         grid.width, grid.height, videoEncoder->UsageName().c_str(),
                         config.videoBitrateMbps, useGpuEncode ? ", gpu" : "");
                } else {
                    Logf(
                        "video: HEVC encoder init failed (%s); using lossless tile_batch only\n",
                        videoError.c_str());
                    videoSession.SetSupported(false);
                }
            }

            const uint16_t configFlags = videoSession.Supported() ? kConfigFlagHevc : 0;
            if (!server.Send(MakeConfig(grid, frameSeq, configFlags))) {
                return SessionEnd::kDisconnected;
            }
            if (!configSent) {
                capsWaitUntil = now + kClientCapsWait;
            }
            configSent = true;
            videoSession.OnConfigResent();
            // 前の画面と比べず、全タイルを変化扱いにしてハッシュも作り直す。
            // 溜めていた変化の印は古い grid のものなので捨てる（全タイルを送るので要らない）
            previousFrame.clear();
            hashStale.assign(static_cast<size_t>(grid.TileCount()), 1);
            pending.Reset();
            if (!videoSession.InVideoMode()) {
                // 動画モード中の解像度変更は、可逆キーフレームを送らず次の hevc_frame を
                // IDR にするだけ（videoSession.OnConfigResent() が設定済み）
                keyframe = true;
            }
            resized = true;
        }

        // GPU 直結（useGpuEncode）で、デバイスロスト・モニタ再オープンでソースの D3D11 デバイスが
        // 作り直された（世代が進んだ）が、解像度は変わらなかった場合。videoEncoder は古いデバイスを
        // 指したままになるので、resized と同じ理由で作り直す（IDR を要求する）
        if (!resized && useGpuEncode && videoEncoder != nullptr &&
            source.GpuDeviceGeneration() != videoDeviceGeneration) {
            Logf("video: capture GPU device changed; rebuilding the HEVC encoder\n");
            std::string rebuildError;
            if (initVideoEncoder(&rebuildError)) {
                Logf("video: HEVC encoder rebuilt for the new device (usage=%s)\n",
                     videoEncoder->UsageName().c_str());
                videoSession.RequestKeyframe();
            } else {
                Logf(
                    "video: HEVC encoder rebuild failed after a device change (%s); falling back "
                    "to lossless tile_batch\n",
                    rebuildError.c_str());
                videoSession.SetSupported(false);
            }
        }

        // --video hevc は最初から動画にする。接続直後は可逆キーフレームを送らずに client_caps を待ち、
        // 届いたら最初の hevc_frame（IDR）から始める。期限までに届かなければ旧クライアントとみなして
        // 可逆で送る（期限の時刻には WaitForFrame が起きる）
        if (videoSession.WaitingForCaps()) {
            // config より先に届いていた client_caps は、flags bit0 を立てたこの時点で反映する
            bool earlyCaps = false;
            if (server.TakeClientCapsChange(&earlyCaps)) {
                videoSession.OnClientCaps(earlyCaps);
            }
        }
        if (videoSession.WaitingForCaps() && now < capsWaitUntil) {
            continue;
        }

        FrameTiming timing;
        const bool timed = source.LastFrameTiming(&timing);
        if (timed) {
            statCaptureLatency.Add(now - timing.captured);
            statWait.Add(now - timing.arrived);
        }

        // 流量制御（docs/protocol.md の batch_ack）。未確認の tile_batch が kMaxUnackedFrames
        // フレーム分以上残っていれば、このフレームの tile_batch は送らない（キーフレームと
        // 再送要求への応答も含む）。previousFrame・keyframe・再送要求はそのまま残し、変わりうる
        // タイルの印だけを溜める。batch_ack で未確認が減ると受信スレッドが Wake で起こすので、
        // そのときの画面を溜まった変化ごとまとめて送る（途中のフレームは飛ばす）
        const bool flowBlocked = server.UnackedFrames() >= kMaxUnackedFrames;
        if (!videoSession.InVideoMode()) {
            // 動画モード中は可逆差分の比較をしないので、候補タイルを溜める必要がない
            // （抜けるときに previousFrame ごとリセットする）
            pending.Add(grid, source.Updated(),
                        source.DirtyRects(&dirtyRects) ? &dirtyRects : nullptr);
        }
        if (flowBlocked) {
            const uint64_t acked = server.AckedPackets();
            if (!ackStallTracking || acked != ackStallCount) {
                ackStallTracking = true;
                ackStallCount = acked;
                ackStallSince = now;
            } else if (!ackStallWarned && now - ackStallSince >= kAckStallWarning) {
                Logf("waiting for batch_ack; the client may not support flow control\n");
                ackStallWarned = true;
            }
        } else {
            ackStallTracking = false;
        }

        // total / e2e の起点。見送ったフレームがあれば、その最初のフレームから数える
        // （見送りで遅れたぶんを統計に含める）
        bool originTimed = timed;
        Clock::time_point originCaptured = timing.captured;
        Clock::time_point originArrived = timing.arrived;

        size_t changedCount = 0;
        EncodeStats encodeStats;
        bool diffed = false;
        tiles.clear();

        if (videoSession.InVideoMode()) {
            // ---- 動画モード（--video hevc）: hevc_frame を送る ----
            // 再送要求は同じ間隔で取り出す。count=0（全画面要求）は次の hevc_frame を IDR に
            // する要求として扱う。個別タイルの要求は動画モード中は意味がないので捨てる
            if (flowBlocked) {
                resendDeferred = false;
            } else if (now - lastResend >= kResendInterval) {
                std::vector<TileIndex> resendTiles;
                bool resendAll = false;
                server.TakeResendRequests(&resendTiles, &resendAll);
                if (resendAll) {
                    videoSession.RequestKeyframe();
                }
                if (resendAll || !resendTiles.empty()) {
                    lastResend = now;
                }
                resendDeferred = false;
            } else {
                resendDeferred = true;
            }

            // tile_batch と同じ流量制御。未確認が kMaxUnackedFrames フレーム分以上残っていれば
            // このフレームはエンコードも送信もせず、次に送れるようになったときの最新だけを送る
            if (flowBlocked) {
                ++statSkippedFrames;
            } else {
                // GPU 直結のときは CaptureSource が持つ GPU テクスチャをそのまま渡す（CPU 読み戻し
                // なし）。まだ 1 枚も届いていなければ（接続直後の 1 周回だけ起こりうる）何もしない
                ID3D11Texture2D* const gpuTexture = useGpuEncode ? source.GpuTexture() : nullptr;
                if (useGpuEncode && gpuTexture == nullptr) {
                    // 何も送らない。次の周回で GPU テクスチャが揃っているはず
                } else {
                    const bool forceIdr = videoSession.TakeNeedsIdr();
                    std::vector<uint8_t> encoded;
                    bool isIdr = false;
                    std::string videoError;
                    const Clock::time_point encodeStart = Clock::now();
                    const bool ok =
                        useGpuEncode
                            ? videoEncoder->EncodeTexture(gpuTexture, forceIdr, &encoded, &isIdr,
                                                          &videoError)
                            : videoEncoder->Encode(frame.data(),
                                                   static_cast<size_t>(grid.width) * 4, forceIdr,
                                                   &encoded, &isIdr, &videoError);
                    statEncode.Add(Clock::now() - encodeStart);
                    if (!ok) {
                        if (videoError != lastVideoEncodeError) {
                            Logf("video: encode failed (%s); requesting a keyframe\n",
                                 videoError.c_str());
                            lastVideoEncodeError = videoError;
                        }
                        videoSession.RequestKeyframe();
                        // 連続失敗が続くと動画モードのまま何も送られず Quest の画面が止まるので、
                        // しきい値に達したらエンコーダを 1 回作り直し、それも failed だったら可逆に戻す
                        switch (videoSession.OnEncodeFailure()) {
                            case EncodeFailureAction::kNone:
                                break;
                            case EncodeFailureAction::kRebuildEncoder: {
                                Logf(
                                    "video: repeated encode failures; rebuilding the HEVC "
                                    "encoder\n");
                                std::string rebuildError;
                                if (initVideoEncoder(&rebuildError)) {
                                    Logf("video: HEVC encoder rebuilt (usage=%s)\n",
                                         videoEncoder->UsageName().c_str());
                                } else {
                                    Logf(
                                        "video: HEVC encoder rebuild failed (%s); falling back "
                                        "to lossless tile_batch\n",
                                        rebuildError.c_str());
                                    videoSession.SetSupported(false);
                                }
                                break;
                            }
                            case EncodeFailureAction::kGiveUp:
                                Logf(
                                    "video: encode still failing after rebuilding the encoder; "
                                    "falling back to lossless tile_batch\n");
                                videoEncoder.reset();
                                videoSession.SetSupported(false);
                                break;
                        }
                    } else {
                        lastVideoEncodeError.clear();
                        videoSession.OnEncodeSuccess();
                        std::vector<uint8_t> packet = BuildHevcFrame(
                            frameSeq, isIdr, static_cast<uint16_t>(grid.width),
                            static_cast<uint16_t>(grid.height), encoded.data(), encoded.size());
                        const size_t packetBytes = packet.size();
                        std::vector<std::vector<uint8_t>> packets;
                        packets.push_back(std::move(packet));
                        const Clock::time_point sendStart = Clock::now();
                        // 未確認の記録に積んでから送る（tile_batch と同じ経路。batch_ack が
                        // 追いつくまで次のフレームは送らない）
                        if (!server.SendTileBatches(packets, frameSeq)) {
                            return SessionEnd::kDisconnected;
                        }
                        const Clock::time_point sent = Clock::now();
                        statSend.Add(sent - sendStart);
                        statPacketBytes += packetBytes;
                        if (originTimed) {
                            statTotal.Add(sent - originArrived);
                            statEndToEnd.Add(sent - originCaptured);
                        }
                        lastChange = now;
                        ++statFrames;
                        ++statVideoFrames;
                        if (isIdr) {
                            ++statIdrCount;
                        }
                    }
                }
                // tile_batch の diffed と同じ役目（上限の間隔は実際に処理した周回だけ数える）
                if (frameDriven) {
                    nextFrame = now + period;
                }
            }
            // 動画モード中は tile_batch も tile_hashes も送らない（ping は続ける。docs/protocol.md）
        } else {
            // ---- 可逆差分（既定。動画モードへ入る前・リファイン中も含む） ----

            // 差分検出。前に送った画面と memcmp で比べる。キャプチャは画面が変わったときしか
            // 更新されないので、更新がなければ比べない。変化領域が分かればそのタイルだけを比べる
            const Clock::time_point diffStart = Clock::now();
            if (flowBlocked) {
                if (source.Updated()) {
                    ++statSkippedFrames;
                }
                if (timed) {
                    pending.NoteSkippedFrame(timing.captured, timing.arrived);
                }
            } else if (pending.Updated() || resized || previousFrame.size() != frame.size()) {
                if (pending.SkippedFrameTiming(&originCaptured, &originArrived)) {
                    originTimed = true;
                }
                UpdateChangedTiles(frame, grid, pending.Candidates(), &previousFrame, &changed);
                for (size_t i = 0; i < changed.size() && i < hashStale.size(); ++i) {
                    hashStale[i] |= changed[i];
                }
                pending.Reset();
                diffed = true;
                // 上限の間隔は画面を比べた周回だけ数える。届かない間の起床と、見送った周回では
                // 進めない（batch_ack の直後に溜まった変化を送るとき、上限の待ちを乗せない）。
                // 見送り中に読み戻すのは WGC のフレームが届いたときだけなので、回数はリフレッシュ
                // レートで頭打ち
                if (frameDriven) {
                    nextFrame = now + period;
                }
            } else {
                changed.assign(static_cast<size_t>(grid.TileCount()), 0);
            }

            // 再送要求は kResendInterval に 1 回だけ取り出す。残りは受信スレッド側に溜まったまま
            std::vector<TileIndex> resendTiles;
            bool resendAll = false;
            if (flowBlocked) {
                // 見送っている間は取り出さない（送れるようになってから応える）。
                // 起きるのは batch_ack の Wake なので、再送の間隔待ちの時刻では起きなくてよい
                resendDeferred = false;
            } else if (now - lastResend >= kResendInterval) {
                server.TakeResendRequests(&resendTiles, &resendAll);
                if (resendAll || !resendTiles.empty()) {
                    lastResend = now;
                }
                resendDeferred = false;
            } else {
                resendDeferred = true;
            }

            // keyframe を消費してタイルを送り切ったら、動画モードへ入る・リファインを終える
            // 判定に使う（videoSession.OnFullLosslessSent()）
            const bool keyframeThisFrame = keyframe;
            if (!flowBlocked) {
                CollectTiles(grid, changed, keyframe, resendTiles, resendAll, &marks, &tiles,
                            &changedCount);
                keyframe = false;
            }
            if (diffed) {
                statDiff.Add(Clock::now() - diffStart);
            }

            // 変化がなければ tile_batch は送らない。その間も tile_hashes は送り続けるので、
            // クライアントは取りこぼしを検出でき、無通信での切断判定にも引っかからない
            if (!tiles.empty()) {
                const Clock::time_point encodeStart = Clock::now();
                const std::vector<std::vector<uint8_t>> packets =
                    EncodeTileBatches(frame, grid, tiles, frameSeq, &encodeStats);
                const Clock::time_point sendStart = Clock::now();
                statEncode.Add(sendStart - encodeStart);
                // 未確認の記録に積んでから送る。batch_ack が追いつくまで次のフレームは送らない
                if (!server.SendTileBatches(packets, frameSeq)) {
                    return SessionEnd::kDisconnected;
                }
                const Clock::time_point sent = Clock::now();
                statSend.Add(sent - sendStart);
                if (originTimed) {
                    statTotal.Add(sent - originArrived);
                    statEndToEnd.Add(sent - originCaptured);
                }
            }
            if (!flowBlocked && keyframeThisFrame) {
                videoSession.OnFullLosslessSent();
            }

            // 再送要求に応えたフレームも「送っている」ので idle にはしない
            if (encodeStats.tileCount > 0) {
                lastChange = now;
            }

            // tile_hashes は流量制御の対象外。previousFrame（最後に送った画面）のハッシュを送るので、
            // 見送っている間の変化は載らない（載せると Quest が送る予定のタイルまで再送要求してくる）。
            // 解像度が変わってから最初の tile_batch を見送っている間、動画モードへ入る前の
            // キーフレーム待ち・リファイン中は、載せる画面がないか再開してはいけないので送らない
            if (now - lastHashes >= kHashInterval) {
                lastHashes = now;
                if (!videoSession.NeedsRefine() && HasSentScreen(previousFrame, grid)) {
                    const Clock::time_point hashStart = Clock::now();
                    RefreshStaleHashes(previousFrame, grid, &hashStale, &hashes);
                    statHash.Add(Clock::now() - hashStart);
                    if (!server.Send(BuildTileHashes(hashes, frameSeq))) {
                        return SessionEnd::kDisconnected;
                    }
                }
            }

            // fps は画面を比べたか何か送った周回だけ数える（ping や統計のための起床は数えない）
            if (diffed || !tiles.empty()) {
                ++statFrames;
            }
        }

        ++frameSeq;
        statChangedTiles += changedCount;
        statRawBytes += encodeStats.rawBytes;
        statEncodedBytes += encodeStats.encodedTileBytes;
        statPacketBytes += encodeStats.packetBytes;

        const auto statElapsed = now - lastStat;
        if (statElapsed >= kStatInterval) {
            const double seconds = std::chrono::duration<double>(statElapsed).count();
            const double ratio =
                statEncodedBytes > 0
                    ? static_cast<double>(statRawBytes) / static_cast<double>(statEncodedBytes)
                    : 0.0;
            const bool idle = now - lastChange >= kIdleThreshold;
            // キャプチャなら WGC から届いたフレーム数（cap）と読み戻し時間を足す
            // full は画面全体を読み戻した回数（残りは変化領域だけ）
            char captureText[128] = "";
            CaptureStats capture;
            if (source.TakeCaptureStats(&capture)) {
                std::snprintf(captureText, sizeof(captureText),
                              " cap=%.1f readback=%.2fms(max %.2f) full=%zu/%zu",
                              static_cast<double>(capture.arrivedFrames) / seconds,
                              capture.readbacks > 0
                                  ? capture.readbackMs / static_cast<double>(capture.readbacks)
                                  : 0.0,
                              capture.readbackMaxMs, capture.fullReadbacks, capture.readbacks);
            }
            // pong が返ってこないクライアント（ping 未対応）なら rtt=-
            RttStats rtt;
            server.TakeRttStats(&rtt);
            char rttText[48] = " rtt=-";
            if (rtt.count > 0) {
                std::snprintf(rttText, sizeof(rttText), " rtt=%.2fms(max %.2f)",
                              rtt.totalMs / static_cast<double>(rtt.count), rtt.maxMs);
            }
            // 流量制御。skipped: 見送ったフレーム数、unacked_max: 未確認の tile_batch の最大
            // （フレーム数とバイト数）
            FlowStats flow;
            server.TakeFlowStats(&flow);
            char flowText[80];
            std::snprintf(flowText, sizeof(flowText), " skipped=%zu unacked_max=%zu(%.1f KiB)",
                          statSkippedFrames, flow.maxUnackedFrames,
                          static_cast<double>(flow.maxUnackedBytes) / 1024.0);
            // mode: この 1 秒に hevc_frame を送っていれば video、そうでなければ lossless
            // （動画モードの出入りが 1 秒の途中で起きても、送った実績で決める）。
            // idr: --video hevc のときだけ、その 1 秒で送った IDR フレーム数を出す
            // （--video off の出力形式は変えない）
            const char* modeText = statVideoFrames > 0 ? "video" : "lossless";
            char idrText[24] = "";
            if (config.video == VideoMode::kHevc) {
                std::snprintf(idrText, sizeof(idrText), " idr=%zu", statIdrCount);
            }
            Logf("[stat] fps=%.1f tiles=%.1f/%d sent=%.1f KiB/s ratio=%.2fx%s%s%s mode=%s%s%s\n",
                 static_cast<double>(statFrames) / seconds,
                 statFrames > 0
                     ? static_cast<double>(statChangedTiles) / static_cast<double>(statFrames)
                     : 0.0,
                 grid.TileCount(), static_cast<double>(statPacketBytes) / 1024.0 / seconds, ratio,
                 captureText, rttText, flowText, modeText, idrText, idle ? " (idle)" : "");
            // 遅延の内訳（ミリ秒、平均(max 最大)）
            std::string latency = "[lat]";
            AppendTiming(&latency, "cap", statCaptureLatency);
            AppendTiming(&latency, "wait", statWait);
            AppendTiming(&latency, "diff", statDiff);
            AppendTiming(&latency, "enc", statEncode);
            AppendTiming(&latency, "send", statSend);
            AppendTiming(&latency, "total", statTotal);
            AppendTiming(&latency, "e2e", statEndToEnd);
            AppendTiming(&latency, "hash", statHash);
            Logf("%s\n", latency.c_str());

            const double sentFps = static_cast<double>(statFrames) / seconds;
            const double sentKiBps = static_cast<double>(statPacketBytes) / 1024.0 / seconds;
            const double rttMs = rtt.count > 0 ? rtt.totalMs / static_cast<double>(rtt.count) : -1.0;
            const double totalMs = statTotal.count > 0
                                       ? statTotal.totalMs / static_cast<double>(statTotal.count)
                                       : -1.0;
            const double encMs = statEncode.count > 0
                                     ? statEncode.totalMs / static_cast<double>(statEncode.count)
                                     : -1.0;
            UpdateStats([&](ServerRunnerStats& s) {
                s.running = true;
                s.connected = true;
                s.mode = modeText;
                s.sentFps = sentFps;
                s.sentKiBps = sentKiBps;
                s.rttMs = rttMs;
                s.totalLatencyMs = totalMs;
                s.encodeLatencyMs = encMs;
                s.idle = idle;
            });

            lastStat = now;
            statFrames = 0;
            statChangedTiles = 0;
            statRawBytes = 0;
            statEncodedBytes = 0;
            statPacketBytes = 0;
            statSkippedFrames = 0;
            statIdrCount = 0;
            statVideoFrames = 0;
            statCaptureLatency = TimingStat();
            statWait = TimingStat();
            statDiff = TimingStat();
            statEncode = TimingStat();
            statSend = TimingStat();
            statTotal = TimingStat();
            statEndToEnd = TimingStat();
            statHash = TimingStat();
        }
    }
    return SessionEnd::kDisconnected;
}

}  // namespace qvdp
