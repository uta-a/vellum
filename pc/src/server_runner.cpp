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

bool BeginTimerResolution() { return timeBeginPeriod(1) == TIMERR_NOERROR; }
void EndTimerResolution() { timeEndPeriod(1); }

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

    // screen 0 の画面の出どころ。listen まで済んだら SessionScreen に渡す
    std::unique_ptr<FrameSource> source;
    if (config.captureMonitor >= 0) {
        CaptureLimits limits;
        limits.maxDimension = kMaxCaptureSize;
        limits.maxPixels = kMaxCapturePixels;
        source = OpenCaptureSource(config.captureMonitor, config.captureCursor,
                                   config.dirtyRegions, limits, error);
        if (source == nullptr) {
            if (timerResolutionActive_) {
                EndTimerResolution();
                timerResolutionActive_ = false;
            }
            return false;
        }
        Logf("source: capture monitor %d%s\n", config.captureMonitor,
             config.captureCursor ? "" : " (no cursor)");
    } else if (!config.dir.empty()) {
        source = OpenDirectorySource(config.dir, config.width, config.height, error);
        if (source == nullptr) {
            if (timerResolutionActive_) {
                EndTimerResolution();
                timerResolutionActive_ = false;
            }
            return false;
        }
        Logf("source: %s\n", config.dir.c_str());
    } else {
        source = OpenSyntheticSource(config.width, config.height, config.scenario);
        Logf("source: synthetic (%s)\n", SyntheticScenarioName(config.scenario));
    }

    const TileGrid grid = MakeTileGrid(source->Width(), source->Height());

    char fpsText[48];
    if (!source->FrameDriven()) {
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
        const bool frameDriven = source->FrameDriven();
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
        if (timerResolutionActive_) {
            EndTimerResolution();
            timerResolutionActive_ = false;
        }
        return false;
    }
    // フレームの到着を待っている間に再送要求・batch_ack・切断があったら、次のフレームを待たずに
    // 起きる
    FrameSource* const waiter = source.get();
    server_->Channel(0)->SetWakeNotifier([waiter] { waiter->Wake(); });
    screen_ = std::make_unique<SessionScreen>(
        0u, std::move(source), config, [this](const std::string& line) { EmitLog(line); },
        [this](const ScreenStats& screenStats) {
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
        });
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
        screen_->StartSession(*server_, *server_->Channel(screen_->Id()));
        const SessionEnd end = screen_->WaitSession();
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
    if (screen_) {
        // 画面の送信ループが接続中ならこれで起こし、次の周回の停止要求のチェックで速やかに抜ける
        screen_->RequestStop();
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
    screen_.reset();
    if (timerResolutionActive_) {
        EndTimerResolution();
        timerResolutionActive_ = false;
    }
}

}  // namespace qvdp
