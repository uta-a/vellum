#include "server_runner.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "address.h"
#include "audio_source.h"
#include "discovery_responder.h"
#include "multi_screen.h"
#include "platform/os_util.h"
#include "protocol.h"
#include "session_screen.h"
#include "tiles.h"
#include "video_encoder.h"

// main.cpp にあった、実モニタのキャプチャ・連番 PNG・合成パターンのいずれかを画面内容として
// QVDP v1（docs/protocol.md）で送るサーバー本体（待ち受け〜RunSession）のライブラリ化。
// 画面ごとの送信ループは SessionScreen（session_screen.cpp）に分けてあり、ここは待ち受け・
// LAN 探索・全体の統計・SessionScreen の生成と破棄を受け持つ。
// CLI（pc/src/main.cpp）と GUI（pc/gui）の両方から使う。printf は Logf/Errorf に置き換えて
// あるが、CLI 側がそれぞれ stdout/stderr にそのまま出すコールバックを渡すので、
// CLI の出力そのものは変わらない。

namespace qvdp {

namespace {

// キャプチャで送る画面の上限。Quest 側の config 検証（net_protocol.h の kMaxDimension と
// kMaxPixels）に合わせる
constexpr int kMaxCaptureSize = 8192;
constexpr int64_t kMaxCapturePixels = 16ll * 1024 * 1024;

// RunConnection が画面の様子を見直す間隔の上限（知らせが来ればすぐ起きる）
constexpr auto kConnectionPoll = std::chrono::milliseconds(50);
// 複数画面を順に始めるとき、1 つ前の画面が最初のフレームを送らないまま（モニタが外れている等）
// これだけ経ったら、待たずに次の画面を始める
constexpr auto kScreenStartFallback = std::chrono::seconds(2);

bool BeginTimerResolution() { return BeginHighResTimer(); }
void EndTimerResolution() { EndHighResTimer(); }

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

    // Start の途中で失敗したときの後片付け
    auto failStart = [this]() {
        if (timerResolutionActive_) {
            EndTimerResolution();
            timerResolutionActive_ = false;
        }
        return false;
    };

    // 画面の出どころ。sources[i] が screen_id i。listen まで済んだら SessionScreen に渡す
    std::vector<std::unique_ptr<FrameSource>> sources;
    std::vector<std::string> keys;
    if (!config.captureMonitors.empty()) {
        if (!ValidateCaptureList(config.captureMonitors, error)) {
            *error = "invalid monitor list: " + *error;
            return failStart();
        }
        const bool multi = config.captureMonitors.size() >= 2;
        // 画面が 2 つ以上なら screen_list に載せるモニタの key を引いておく（1 つなら送らない）
        std::vector<MonitorInfo> monitors;
        if (multi) {
            std::string listError;
            if (!ListMonitors(&monitors, &listError)) {
                monitors.clear();  // key が引けなくても送れる（key は空で送る）
            }
        }
        CaptureLimits limits;
        limits.maxDimension = kMaxCaptureSize;
        limits.maxPixels = kMaxCapturePixels;
        for (size_t i = 0; i < config.captureMonitors.size(); ++i) {
            const int index = config.captureMonitors[i];
            std::unique_ptr<FrameSource> source = OpenCaptureSource(
                index, config.captureCursor, config.dirtyRegions, limits, error);
            if (source == nullptr) {
                return failStart();
            }
            const std::string key = static_cast<size_t>(index) < monitors.size()
                                        ? monitors[static_cast<size_t>(index)].key
                                        : std::string();
            if (!multi) {
                Logf("source: capture monitor %d%s\n", index,
                     config.captureCursor ? "" : " (no cursor)");
            } else {
                Logf("source: capture monitor %d%s as screen %zu (key %s)\n", index,
                     config.captureCursor ? "" : " (no cursor)", i, key.c_str());
            }
            sources.push_back(std::move(source));
            keys.push_back(key);
        }
    } else if (!config.dir.empty()) {
        std::unique_ptr<FrameSource> source =
            OpenDirectorySource(config.dir, config.width, config.height, error);
        if (source == nullptr) {
            return failStart();
        }
        Logf("source: %s\n", config.dir.c_str());
        sources.push_back(std::move(source));
        keys.emplace_back();
    } else {
        sources.push_back(OpenSyntheticSource(config.width, config.height, config.scenario));
        keys.emplace_back();
        Logf("source: synthetic (%s)\n", SyntheticScenarioName(config.scenario));
    }

    for (size_t i = 0; i < sources.size(); ++i) {
        const FrameSource& source = *sources[i];
        // screen 0 の行は従来どおり。それ以外の画面は行頭に画面の印を付ける
        const std::string prefix = i == 0 ? std::string() : "screen " + std::to_string(i) + ": ";
        const TileGrid screenGrid = MakeTileGrid(source.Width(), source.Height());

        char fpsText[48];
        if (!source.FrameDriven()) {
            std::snprintf(fpsText, sizeof(fpsText), "fps=%.1f", config.fps);
        } else {
            std::snprintf(fpsText, sizeof(fpsText), "on frame arrival (max %.1f fps)",
                          config.fpsSpecified ? config.fps : kDefaultCaptureMaxFps);
        }
        Logf("%sscreen: %dx%d tiles=%dx%d (%d) %s\n", prefix.c_str(), screenGrid.width,
             screenGrid.height, screenGrid.tilesX, screenGrid.tilesY, screenGrid.TileCount(),
             fpsText);

        // --video hevc: 起動時にこの解像度でエンコーダを作れるか確かめ、結果を 1 行出す
        // （実際に使うインスタンスは SessionScreen が解像度ごとに作り直す。ここでは疎通確認だけ）
        if (config.video == VideoMode::kHevc) {
            VideoEncoder probeEncoder;
            std::string videoError;
            const bool frameDriven = source.FrameDriven();
            const double probeFpsD =
                frameDriven && !config.fpsSpecified ? kDefaultCaptureMaxFps : config.fps;
            const int probeFps = std::max(1, static_cast<int>(std::lround(probeFpsD)));
            if (probeEncoder.Init(screenGrid.width, screenGrid.height, probeFps,
                                  config.videoBitrateMbps, &videoError)) {
                Logf("%svideo: HEVC encoder available (%dx%d, usage=%s, bitrate=%dMbps)\n",
                     prefix.c_str(), screenGrid.width, screenGrid.height,
                     probeEncoder.UsageName().c_str(), config.videoBitrateMbps);
            } else {
                Logf(
                    "%svideo: HEVC encoder init failed (%s); vellum-server will fall back to "
                    "lossless tile_batch only\n",
                    prefix.c_str(), videoError.c_str());
            }
        }
    }

    const TileGrid grid = MakeTileGrid(sources[0]->Width(), sources[0]->Height());

    server_ = std::make_unique<Server>();
    server_->SetLogCallback([this](const std::string& line) { EmitLog(line); });
    // screen 0 に複数画面の client_caps が届いたら、RunConnection の待ちを起こす
    server_->SetMultiScreenNotifier([this] { NotifyConnectionEvent(); });
    if (!server_->Start(config.port, config.bindAddress, grid, error)) {
        server_.reset();
        return failStart();
    }
    // フレームの到着を待っている間に再送要求・batch_ack・切断があったら、次のフレームを待たずに
    // 起きる（screen 0 以外は、接続ごとに Server::AddChannel で同じものを渡す）
    FrameSource* const waiter = sources[0].get();
    server_->Channel(0)->SetWakeNotifier([waiter] { waiter->Wake(); });
    const size_t screenCount = sources.size();
    screens_.clear();
    for (size_t i = 0; i < screenCount; ++i) {
        // GUI の統計（ServerRunnerStats）は screen 0 のもの
        SessionScreen::StatsCallback statsCallback;
        if (i == 0) {
            statsCallback = [this](const ScreenStats& screenStats) {
                UpdateStats([&](ServerRunnerStats& s) {
                    s.running = true;
                    s.connected = true;
                    s.mode = screenStats.mode;
                    s.sentFps = screenStats.sentFps;
                    s.sentKiBps = screenStats.sentKiBps;
                    s.rttMs = screenStats.rttMs;
                    s.totalLatencyMs = screenStats.totalLatencyMs;
                    s.encodeLatencyMs = screenStats.encodeLatencyMs;
                    s.idle = screenStats.idle;
                });
            };
        }
        auto screen = std::make_unique<SessionScreen>(
            static_cast<uint32_t>(i), screenCount, std::move(sources[i]), config,
            [this](const std::string& line) { EmitLog(line); }, std::move(statsCallback));
        screen->SetEventNotifier([this] { NotifyConnectionEvent(); });
        screens_.push_back(std::move(screen));
    }
    screenKeys_ = std::move(keys);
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

    audioEnabled_ = config.audio;
    running_.store(true);
    UpdateStats([](ServerRunnerStats& s) { s.running = true; });
    thread_ = std::thread([this] { ThreadMain(); });
    return true;
}

void ServerRunner::ThreadMain() {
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
        const SessionEnd end = RunConnection();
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

void ServerRunner::NotifyConnectionEvent() {
    {
        std::lock_guard<std::mutex> lock(eventMutex_);
        eventPending_ = true;
    }
    eventCv_.notify_all();
}

SessionEnd ServerRunner::RunConnection() {
    using Clock = std::chrono::steady_clock;
    {
        std::lock_guard<std::mutex> lock(eventMutex_);
        eventPending_ = false;
    }
    // screen 0 から始める。screen 0 以外は、クライアントが client_caps の bit1 で複数画面を
    // 受けられると言ってくるまで一切送らない（旧クライアントは screen_id が 0 以外のパケットで
    // 切断するため。docs/protocol.md「複数画面」）
    screens_[0]->StartSession(*server_, *server_->Channel(0));

    // フェーズ 10: 音声ループバック（有効時のみ。失敗しても映像配信は継続する）
    std::unique_ptr<AudioSource> audioSource;
    std::atomic<uint16_t> audioSeq{0};
    if (audioEnabled_) {
        std::string audioErr;
        audioSource = OpenAudioLoopback(
            [this, &audioSeq](uint32_t sampleRate, uint8_t channels, const uint8_t* pcm,
                              size_t len) {
                if (!stopRequested_.load() && server_ && server_->Connected()) {
                    const uint16_t seq = audioSeq.fetch_add(1, std::memory_order_relaxed);
                    server_->Send(BuildAudioFrame(seq, sampleRate, channels, pcm, len));
                }
            },
            &audioErr);
        if (audioSource) {
            Logf("audio: streaming 48kHz stereo PCM loopback\n");
        } else {
            Errorf("audio: loopback unavailable (%s); continuing without audio\n",
                   audioErr.c_str());
        }
    }
    size_t started = 1;
    size_t target = 1;  // この接続で使う画面の数（交渉で決まる）
    bool negotiated = false;
    Clock::time_point lastStart = Clock::now();
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(eventMutex_);
            eventCv_.wait_for(lock, kConnectionPoll, [this] { return eventPending_; });
            eventPending_ = false;
        }
        bool ended = false;
        for (size_t i = 0; i < started; ++i) {
            ended = ended || screens_[i]->SessionFinished();
        }
        if (ended || stopRequested_.load() || !server_->Connected()) {
            break;
        }

        uint32_t capsFlags = 0;
        if (!negotiated && screens_.size() >= 2 && server_->TakeMultiScreenCaps(&capsFlags)) {
            negotiated = true;
            const ScreenNegotiation negotiation = NegotiateScreens(capsFlags, screens_.size());
            if (negotiation.sendScreenList) {
                // 画面の状態を足してから screen_list を送る（一覧を受けたクライアントがすぐ
                // その画面宛てに送ってきても受け付けられるように）
                bool added = true;
                for (size_t i = 1; i < negotiation.screenCount; ++i) {
                    FrameSource* const waiter = &screens_[i]->Source();
                    added = added && server_->AddChannel(static_cast<uint32_t>(i), [waiter] {
                                         waiter->Wake();
                                     }) != nullptr;
                }
                if (!added) {
                    server_->DropClient("internal error: screen_id reused in a connection");
                    break;
                }
                if (!server_->Send(BuildScreenList(
                        MakeScreenListEntries(screenKeys_, negotiation.screenCount), 0))) {
                    break;
                }
                target = negotiation.screenCount;
                Logf("multi-screen: the client accepts %u screens; sending %zu\n",
                     static_cast<unsigned>(ClientCapMaxScreens(capsFlags)), target);
            }
        }

        // 画面を順に始める。複数画面の IDR（可逆キーフレーム）を同じ時期に出さないよう、
        // 1 つ前の画面が最初のフレームを送り終えてから次を始める
        if (started < target && (screens_[started - 1]->FirstFrameSent() ||
                                 Clock::now() - lastStart >= kScreenStartFallback)) {
            screens_[started]->StartSession(*server_,
                                            *server_->Channel(static_cast<uint32_t>(started)));
            ++started;
            lastStart = Clock::now();
        }
    }

    // どれか 1 つが終わった（画面の出どころの失敗等）・接続が切れた・停止要求。まだ回っている画面が
    // あれば接続ごと止めて、全画面を畳む
    bool stillRunning = false;
    for (size_t i = 0; i < started; ++i) {
        stillRunning = stillRunning || !screens_[i]->SessionFinished();
    }
    // 接続がまだ生きていれば先に閉じて、音声スレッドが Send で詰まらないようにしてから止める
    if (server_->Connected()) {
        server_->DropClient(stillRunning ? "a screen stopped sending" : "session ending");
    }
    if (audioSource) {
        audioSource->Stop();
        audioSource.reset();
    }
    SessionEnd end = SessionEnd::kDisconnected;
    for (size_t i = 0; i < started; ++i) {
        if (screens_[i]->WaitSession() == SessionEnd::kSourceFailed) {
            end = SessionEnd::kSourceFailed;
        }
    }
    return end;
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
    NotifyConnectionEvent();
    for (const std::unique_ptr<SessionScreen>& screen : screens_) {
        // 画面の送信ループが接続中ならこれで起こし、次の周回の停止要求のチェックで速やかに抜ける
        screen->RequestStop();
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
    screens_.clear();
    if (timerResolutionActive_) {
        EndTimerResolution();
        timerResolutionActive_ = false;
    }
}

}  // namespace qvdp
