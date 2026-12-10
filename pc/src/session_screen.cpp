#include "session_screen.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <utility>

#include "encoder.h"
#include "multi_screen.h"
#include "protocol.h"
#include "video_encoder.h"

// 画面 1 つぶんの送信ループ（もとは server_runner.cpp の RunSession）。
// ログは LogCallback 経由で ServerRunner に渡すので、CLI・GUI の出力は変わらない。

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

void SessionScreen::TimingStat::Add(Clock::duration elapsed) {
    const double ms = std::chrono::duration<double, std::milli>(elapsed).count();
    ++count;
    totalMs += ms;
    maxMs = std::max(maxMs, ms);
}

// " name=平均(max 最大)" を足す。1 件もなければ " name=-"
void SessionScreen::AppendTiming(std::string* text, const char* name, const TimingStat& stat) {
    char part[64];
    if (stat.count == 0) {
        std::snprintf(part, sizeof(part), " %s=-", name);
    } else {
        std::snprintf(part, sizeof(part), " %s=%.2f(max %.2f)", name,
                      stat.totalMs / static_cast<double>(stat.count), stat.maxMs);
    }
    *text += part;
}

SessionScreen::SessionScreen(uint32_t screenId, size_t screenCount,
                             std::unique_ptr<FrameSource> source, const ServerConfig& config,
                             LogCallback log, StatsCallback stats)
    : screenId_(screenId),
      multiScreen_(screenCount >= 2),
      source_(std::move(source)),
      config_(config),
      log_(std::move(log)),
      stats_(std::move(stats)) {}

SessionScreen::~SessionScreen() {
    RequestStop();
    // 呼び出し側（ServerRunner）は WaitSession で畳んでから破棄するが、念のため
    if (thread_.joinable()) {
        thread_.join();
    }
}

void SessionScreen::StartSession(Server& server, ScreenChannel& channel) {
    firstFrameSent_.store(false);
    sessionFinished_.store(false);
    thread_ = std::thread([this, &server, &channel] {
        sessionEnd_ = Run(server, channel);
        sessionFinished_.store(true);
        Notify();
    });
}

void SessionScreen::NoteFrameSent() {
    if (!firstFrameSent_.exchange(true)) {
        Notify();
    }
}

void SessionScreen::Notify() {
    if (event_) {
        event_();
    }
}

SessionEnd SessionScreen::WaitSession() {
    if (thread_.joinable()) {
        thread_.join();
    }
    return sessionEnd_;
}

void SessionScreen::RequestStop() {
    stopRequested_.store(true);
    // 接続中ならこれで起こし、次の周回の stopRequested_ チェックで速やかに抜ける
    source_->Wake();
}

void SessionScreen::Logf(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    const std::string line = FormatV(fmt, args);
    va_end(args);
    if (log_) {
        // screen 0 は従来どおりの形。それ以外の画面は行頭に画面の印を付ける
        log_(screenId_ == 0 ? line : "screen " + std::to_string(screenId_) + ": " + line);
    }
}

SessionEnd SessionScreen::Run(Server& server, ScreenChannel& channel) {
    FrameSource& source = *source_;
    const ServerConfig& config = config_;
    // 画面ごとのパケット（config・tile_batch・tile_hashes・hevc_frame）のヘッダに、この画面の
    // screen_id を入れる（docs/protocol.md「複数画面」。screen 0 なら 0 のまま）
    const uint32_t screenId = screenId_;
    auto forScreen = [screenId](std::vector<uint8_t> packet) {
        SetPacketScreenId(&packet, screenId);
        return packet;
    };
    // 接続全体の ping と往復時間は screen 0 だけが受け持つ（screen 0 は接続中ずっと存在する）
    const bool sendsPing = screenId_ == 0;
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

    // 画面サイズ（grid_）はキャプチャ対象の解像度で決まり、接続中にも変わりうる。
    // config は最初のフレームで送る（ソースが送れる状態になるまでは送らない）
    grid_ = TileGrid();
    bool configSent = false;
    // 最後にログに出した「送れない理由」。同じ理由を毎フレーム出さない
    std::string unavailableReason;
    // 動画モードでの直前のエンコード失敗理由。同じ理由を毎フレーム出さない
    std::string lastVideoEncodeError;

    // HEVC 動画モード（--video hevc、フェーズ4 段階1）。videoEncoder は解像度が決まる
    // 最初の resize（config 送信）まで作らない。エンコーダは解像度ごとに作り直す
    // （video_encoder.h は Init の再呼び出しを想定していないため、新しいインスタンスに差し替える）
    videoEncoder_.reset();
    videoSession_ = VideoSession();
    bool wasInVideoMode = false;
    // ソースが GPU テクスチャを直接渡せる（CaptureSource）なら、そのデバイスで VideoEncoder を
    // 初期化し、CPU への読み戻しをしない（フェーズ5）。合成パターン・連番 PNG は対応しないので
    // 従来どおり CPU の BGRA を Encode() に渡す
    const bool useGpuEncode = config.video == VideoMode::kHevc && source.GpuDevice().Valid();
    // useGpuEncode のとき、videoEncoder が今使っているデバイスの世代（source.GpuDeviceGeneration()）。
    // デバイスロスト復帰でソースのデバイスが作り直されたら、videoEncoder も作り直す
    uint64_t videoDeviceGeneration = 0;
    // videoEncoder を (作り直して) 初期化する。成功したら videoDeviceGeneration を今のソースの
    // デバイス世代に合わせる。失敗したら videoEncoder を空にして false を返す
    // （videoSession.SetSupported(false) は呼び出し側の責任）
    auto initVideoEncoder = [&](std::string* initError) -> bool {
        videoEncoder_ = std::make_unique<VideoEncoder>();
        const int encoderFps = std::max(1, static_cast<int>(std::lround(fps)));
        const GpuDeviceHandle gpuDevice = useGpuEncode ? source.GpuDevice() : GpuDeviceHandle{};
        if (!videoEncoder_->Init(grid_.width, grid_.height, encoderFps, config.videoBitrateMbps,
                                initError, gpuDevice)) {
            videoEncoder_.reset();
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

    // 動画モードの静止リファイン・未送信フレーム追跡（frameDriven 時）
    StaticRefiner staticRefiner;
    bool videoFrameSent = false;
    bool pendingVideoUpdate = false;
    bool pendingVideoTimed = false;
    Clock::time_point pendingVideoCaptured{};
    Clock::time_point pendingVideoArrived{};
    Clock::time_point videoRetryAfter{};

    stat_ = StatCounters();

    while (server.Connected() && !stopRequested_.load()) {
        // 上限の fps を超えないよう、前にフレームを処理してから 1 周期は空ける
        std::this_thread::sleep_until(nextFrame);
        if (frameDriven) {
            const Clock::time_point waitNow = Clock::now();
            const bool inVideo = videoSession_.InVideoMode();
            const bool flowBlockedNow = channel.UnackedFrames() >= kMaxUnackedFrames;
            const bool canEncodeVideoNow =
                source.State() == SourceState::kReady && (!useGpuEncode || source.GpuFrame().Valid());
            const bool retryReady = waitNow >= videoRetryAfter;
            // 流量制御に引っかかっておらず、実際にエンコード可能な状態で未送信の動画更新が
            // ある場合だけ待たずに即処理する（kUnavailable や !gpuFrame.Valid() での空回りを防ぐ）
            const bool immediateVideoWork =
                inVideo && canEncodeVideoNow && !flowBlockedNow && retryReady &&
                (pendingVideoUpdate || videoSession_.NeedsIdr() || !videoFrameSent);
            if (!immediateVideoWork) {
                // フレームが届くまで待つ。統計・（非動画モード時のみ）tile_hashes・ping・
                // 後回しにした再送要求・静止リファイン・エンコード再試行の時刻には起きる。
                Clock::time_point deadline = lastStat + kStatInterval;
                if (!inVideo) {
                    deadline = std::min(deadline, lastHashes + kHashInterval);
                }
                if (sendsPing && configSent) {
                    deadline = std::min(deadline, lastPing + kPingInterval);
                }
                if (resendDeferred) {
                    deadline = std::min(deadline, lastResend + kResendInterval);
                }
                if (configSent && videoSession_.WaitingForCaps()) {
                    deadline = std::min(deadline, capsWaitUntil);
                }
                if (inVideo && canEncodeVideoNow && !flowBlockedNow) {
                    if (!retryReady) {
                        deadline = std::min(deadline, videoRetryAfter);
                    } else if (staticRefiner.HasPending()) {
                        deadline = std::min(deadline, staticRefiner.NextAt());
                    }
                }
                source.WaitForFrame(deadline);
            }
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
        if (sendsPing && configSent && now - lastPing >= kPingInterval) {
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
        if (videoSession_.Supported() && channel.TakeClientCapsChange(&hevcCapable)) {
            videoSession_.OnClientCaps(hevcCapable);
        }
        if (channel.TakeKeyframeRequested()) {
            videoSession_.RequestKeyframe();
        }
        if (wasInVideoMode && !videoSession_.InVideoMode()) {
            // 動画モードを抜けた（client_caps=0、またはエンコーダの再初期化失敗）。previousFrame は
            // 動画モード中に更新していないので、リファインの全タイル送信で作り直す
            previousFrame.clear();
            hashStale.assign(static_cast<size_t>(grid_.TileCount()), 1);
            pending.Reset();
            staticRefiner.Reset();
            lastHashes = now;
            videoFrameSent = false;
            pendingVideoUpdate = false;
            pendingVideoTimed = false;
            videoRetryAfter = Clock::time_point{};
        }
        wasInVideoMode = videoSession_.InVideoMode();
        if (videoSession_.NeedsFullLosslessSend()) {
            // 動画モードへ入る前の可逆キーフレーム、または動画モードを抜けた後のリファイン
            keyframe = true;
        }

        source.SetVideoMode(videoSession_.InVideoMode());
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
                if (configSent && !videoSession_.InVideoMode() && !videoSession_.NeedsRefine() &&
                    HasSentScreen(previousFrame, grid_)) {
                    RefreshStaleHashes(previousFrame, grid_, &hashStale, &hashes);
                    if (!server.Send(forScreen(BuildTileHashes(hashes, frameSeq)))) {
                        return SessionEnd::kDisconnected;
                    }
                }
            }
            lastStat = now;  // 統計は出さない。止まっている間を統計に混ぜない
            resendDeferred = false;  // 再送要求は送れるようになってから応える
            staticRefiner.Reset();
            pendingVideoUpdate = false;
            pendingVideoTimed = false;
            videoRetryAfter = Clock::time_point{};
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
        if (!configSent || source.Width() != grid_.width || source.Height() != grid_.height) {
            grid_ = MakeTileGrid(source.Width(), source.Height());
            channel.SetGrid(grid_);
            if (configSent) {
                Logf("screen resized: %dx%d tiles=%dx%d (%d)\n", grid_.width, grid_.height,
                     grid_.tilesX, grid_.tilesY, grid_.TileCount());
            }

            // --video hevc: この解像度でエンコーダを作る（作り直す）。video_encoder.h は Init の
            // 再呼び出しを想定していないので、新しいインスタンスに差し替える。失敗したら理由を
            // 1 行出し、このセッションでは以後可逆差分だけで動く（config の flags bit0 は立てない）
            if (config.video == VideoMode::kHevc) {
                std::string videoError;
                if (initVideoEncoder(&videoError)) {
                    videoSession_.SetSupported(true);
                    Logf("video: HEVC encoder ready (%dx%d, usage=%s, bitrate=%dMbps%s)\n",
                         grid_.width, grid_.height, videoEncoder_->UsageName().c_str(),
                         config.videoBitrateMbps, useGpuEncode ? ", gpu" : "");
                } else {
                    Logf(
                        "video: HEVC encoder init failed (%s); using lossless tile_batch only\n",
                        videoError.c_str());
                    videoSession_.SetSupported(false);
                }
            }

            // 画面が 2 つ以上なら screen 0 の config で複数画面を送れることを知らせる
            // （docs/protocol.md「複数画面」の交渉。クライアントが client_caps の bit1 で応える）
            uint16_t configFlags = videoSession_.Supported() ? kConfigFlagHevc : 0;
            if (multiScreen_ && screenId_ == 0) {
                configFlags = static_cast<uint16_t>(configFlags | kConfigFlagMultiScreen);
            }
            if (!server.Send(forScreen(MakeConfig(grid_, frameSeq, configFlags)))) {
                return SessionEnd::kDisconnected;
            }
            if (!configSent) {
                capsWaitUntil = now + kClientCapsWait;
            }
            configSent = true;
            videoSession_.OnConfigResent();
            // 前の画面と比べず、全タイルを変化扱いにしてハッシュも作り直す。
            // 溜めていた変化の印は古い grid のものなので捨てる（全タイルを送るので要らない）
            previousFrame.clear();
            hashStale.assign(static_cast<size_t>(grid_.TileCount()), 1);
            pending.Reset();
            staticRefiner.Reset();
            videoFrameSent = false;
            pendingVideoUpdate = false;
            pendingVideoTimed = false;
            videoRetryAfter = Clock::time_point{};
            if (!videoSession_.InVideoMode()) {
                // 動画モード中の解像度変更は、可逆キーフレームを送らず次の hevc_frame を
                // IDR にするだけ（videoSession.OnConfigResent() が設定済み）
                keyframe = true;
            }
            resized = true;
        }

        // GPU 直結（useGpuEncode）で、デバイスロスト・モニタ再オープンでソースの D3D11 デバイスが
        // 作り直された（世代が進んだ）が、解像度は変わらなかった場合。videoEncoder は古いデバイスを
        // 指したままになるので、resized と同じ理由で作り直す（IDR を要求する）
        if (!resized && useGpuEncode && videoEncoder_ != nullptr &&
            source.GpuDeviceGeneration() != videoDeviceGeneration) {
            Logf("video: capture GPU device changed; rebuilding the HEVC encoder\n");
            std::string rebuildError;
            if (initVideoEncoder(&rebuildError)) {
                Logf("video: HEVC encoder rebuilt for the new device (usage=%s)\n",
                     videoEncoder_->UsageName().c_str());
                videoSession_.RequestKeyframe();
            } else {
                Logf(
                    "video: HEVC encoder rebuild failed after a device change (%s); falling back "
                    "to lossless tile_batch\n",
                    rebuildError.c_str());
                videoSession_.SetSupported(false);
            }
        }

        // --video hevc は最初から動画にする。接続直後は可逆キーフレームを送らずに client_caps を待ち、
        // 届いたら最初の hevc_frame（IDR）から始める。期限までに届かなければ旧クライアントとみなして
        // 可逆で送る（期限の時刻には WaitForFrame が起きる）
        if (videoSession_.WaitingForCaps()) {
            // config より先に届いていた client_caps は、flags bit0 を立てたこの時点で反映する
            bool earlyCaps = false;
            if (channel.TakeClientCapsChange(&earlyCaps)) {
                videoSession_.OnClientCaps(earlyCaps);
            }
        }
        if (videoSession_.WaitingForCaps() && now < capsWaitUntil) {
            continue;
        }

        FrameTiming timing;
        const bool timed = source.LastFrameTiming(&timing);
        if (timed) {
            stat_.captureLatency.Add(now - timing.captured);
            stat_.wait.Add(now - timing.arrived);
        }

        // 流量制御（docs/protocol.md の batch_ack）。未確認の tile_batch が kMaxUnackedFrames
        // フレーム分以上残っていれば、このフレームの tile_batch は送らない（キーフレームと
        // 再送要求への応答も含む）。previousFrame・keyframe・再送要求はそのまま残し、変わりうる
        // タイルの印だけを溜める。batch_ack で未確認が減ると受信スレッドが Wake で起こすので、
        // そのときの画面を溜まった変化ごとまとめて送る（途中のフレームは飛ばす）
        const bool flowBlocked = channel.UnackedFrames() >= kMaxUnackedFrames;
        if (!videoSession_.InVideoMode()) {
            // 動画モード中は可逆差分の比較をしないので、候補タイルを溜める必要がない
            // （抜けるときに previousFrame ごとリセットする）
            pending.Add(grid_, source.Updated(),
                        source.DirtyRects(&dirtyRects) ? &dirtyRects : nullptr);
        }
        if (flowBlocked) {
            const uint64_t acked = channel.AckedPackets();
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

        if (videoSession_.InVideoMode()) {
            // ---- 動画モード（--video hevc）: hevc_frame を送る ----
            // 再送要求は同じ間隔で取り出す。count=0（全画面要求）は次の hevc_frame を IDR に
            // する要求として扱う。個別タイルの要求は動画モード中は意味がないので捨てる
            if (flowBlocked) {
                resendDeferred = false;
            } else if (now - lastResend >= kResendInterval) {
                std::vector<TileIndex> resendTiles;
                bool resendAll = false;
                channel.TakeResendRequests(&resendTiles, &resendAll);
                if (resendAll) {
                    videoSession_.RequestKeyframe();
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
            const bool contentArrived = !frameDriven || source.Updated();
            if (contentArrived) {
                pendingVideoUpdate = true;
                if (timed && !pendingVideoTimed) {
                    // 流量制御で見送った最初のフレーム時刻を保持して、送信時に遅延統計へ含める
                    pendingVideoTimed = true;
                    pendingVideoCaptured = timing.captured;
                    pendingVideoArrived = timing.arrived;
                }
            }
            const bool needIdr = videoSession_.NeedsIdr();
            const bool needContentEncode = pendingVideoUpdate || needIdr || !videoFrameSent;
            const bool needRefineEncode = !needContentEncode && staticRefiner.IsDue(now);
            if (flowBlocked) {
                if (contentArrived) {
                    ++stat_.skippedFrames;
                }
            } else if ((needContentEncode || needRefineEncode) && now >= videoRetryAfter) {
                // GPU 直結のときは CaptureSource が持つ GPU フレームをそのまま渡す（CPU 読み戻し
                // なし）。まだ 1 枚も届いていなければ（接続直後の 1 周回だけ起こりうる）何もしない
                const GpuFrameHandle gpuFrame =
                    useGpuEncode ? source.GpuFrame() : GpuFrameHandle{};
                if (useGpuEncode && !gpuFrame.Valid()) {
                    // 何も送らない。次のフレーム到着で GPU フレームが揃う
                } else {
                    if (pendingVideoTimed) {
                        originTimed = true;
                        originCaptured = pendingVideoCaptured;
                        originArrived = pendingVideoArrived;
                    }
                    const bool forceIdr = videoSession_.TakeNeedsIdr();
                    std::vector<uint8_t> encoded;
                    bool isIdr = false;
                    std::string videoError;
                    const Clock::time_point encodeStart = Clock::now();
                    const bool ok =
                        useGpuEncode
                            ? videoEncoder_->EncodeGpuFrame(gpuFrame, forceIdr, &encoded, &isIdr,
                                                            &videoError)
                            : videoEncoder_->Encode(frame.data(),
                                                   static_cast<size_t>(grid_.width) * 4, forceIdr,
                                                   &encoded, &isIdr, &videoError);
                    stat_.encode.Add(Clock::now() - encodeStart);
                    if (!ok) {
                        if (videoError != lastVideoEncodeError) {
                            Logf("video: encode failed (%s); requesting a keyframe\n",
                                 videoError.c_str());
                            lastVideoEncodeError = videoError;
                        }
                        videoSession_.RequestKeyframe();
                        // 一時的な D3D デバイスロスト復旧中に高速連打で失敗回数を食い潰さないよう
                        // 100ms のバックオフを入れる
                        videoRetryAfter = now + std::chrono::milliseconds(100);
                        // 連続失敗が続くと動画モードのまま何も送られず Quest の画面が止まるので、
                        // しきい値に達したらエンコーダを 1 回作り直し、それも failed だったら可逆に戻す
                        switch (videoSession_.OnEncodeFailure()) {
                            case EncodeFailureAction::kNone:
                                break;
                            case EncodeFailureAction::kRebuildEncoder: {
                                Logf(
                                    "video: repeated encode failures; rebuilding the HEVC "
                                    "encoder\n");
                                std::string rebuildError;
                                if (initVideoEncoder(&rebuildError)) {
                                    Logf("video: HEVC encoder rebuilt (usage=%s)\n",
                                         videoEncoder_->UsageName().c_str());
                                    staticRefiner.Reset();
                                } else {
                                    Logf(
                                        "video: HEVC encoder rebuild failed (%s); falling back "
                                        "to lossless tile_batch\n",
                                        rebuildError.c_str());
                                    videoSession_.SetSupported(false);
                                }
                                break;
                            }
                            case EncodeFailureAction::kGiveUp:
                                Logf(
                                    "video: encode still failing after rebuilding the encoder; "
                                    "falling back to lossless tile_batch\n");
                                videoEncoder_.reset();
                                videoSession_.SetSupported(false);
                                break;
                        }
                    } else {
                        lastVideoEncodeError.clear();
                        videoRetryAfter = Clock::time_point{};
                        videoSession_.OnEncodeSuccess();
                        std::vector<uint8_t> packet = forScreen(BuildHevcFrame(
                            frameSeq, isIdr, static_cast<uint16_t>(grid_.width),
                            static_cast<uint16_t>(grid_.height), encoded.data(), encoded.size()));
                        const size_t packetBytes = packet.size();
                        std::vector<std::vector<uint8_t>> packets;
                        packets.push_back(std::move(packet));
                        const Clock::time_point sendStart = Clock::now();
                        // 未確認の記録に積んでから送る（tile_batch と同じ経路。batch_ack が
                        // 追いつくまで次のフレームは送らない）
                        if (!server.SendTileBatches(channel, packets, frameSeq)) {
                            return SessionEnd::kDisconnected;
                        }
                        NoteFrameSent();
                        const Clock::time_point sent = Clock::now();
                        stat_.send.Add(sent - sendStart);
                        stat_.packetBytes += packetBytes;
                        videoFrameSent = true;
                        if (needContentEncode) {
                            pendingVideoUpdate = false;
                            pendingVideoTimed = false;
                            if (frameDriven) {
                                staticRefiner.OnContentEncoded(sent);
                            }
                            if (originTimed) {
                                stat_.total.Add(sent - originArrived);
                                stat_.endToEnd.Add(sent - originCaptured);
                            }
                            lastChange = now;
                        } else {
                            staticRefiner.OnRefineEncoded(sent);
                        }
                        ++stat_.frames;
                        ++stat_.videoFrames;
                        if (isIdr) {
                            ++stat_.idrCount;
                        }
                    }
                    // 実コンテンツフレームのみ fps 上限の間隔を進める（静止リファイン直後に
                    // 届いたユーザー操作フレームを待たせない）
                    if (frameDriven && needContentEncode) {
                        nextFrame = now + period;
                    }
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
                    ++stat_.skippedFrames;
                }
                if (timed) {
                    pending.NoteSkippedFrame(timing.captured, timing.arrived);
                }
            } else if (pending.Updated() || resized || previousFrame.size() != frame.size()) {
                if (pending.SkippedFrameTiming(&originCaptured, &originArrived)) {
                    originTimed = true;
                }
                UpdateChangedTiles(frame, grid_, pending.Candidates(), &previousFrame, &changed);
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
                changed.assign(static_cast<size_t>(grid_.TileCount()), 0);
            }

            // 再送要求は kResendInterval に 1 回だけ取り出す。残りは受信スレッド側に溜まったまま
            std::vector<TileIndex> resendTiles;
            bool resendAll = false;
            if (flowBlocked) {
                // 見送っている間は取り出さない（送れるようになってから応える）。
                // 起きるのは batch_ack の Wake なので、再送の間隔待ちの時刻では起きなくてよい
                resendDeferred = false;
            } else if (now - lastResend >= kResendInterval) {
                channel.TakeResendRequests(&resendTiles, &resendAll);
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
                CollectTiles(grid_, changed, keyframe, resendTiles, resendAll, &marks, &tiles,
                            &changedCount);
                keyframe = false;
            }
            if (diffed) {
                stat_.diff.Add(Clock::now() - diffStart);
            }

            // 変化がなければ tile_batch は送らない。その間も tile_hashes は送り続けるので、
            // クライアントは取りこぼしを検出でき、無通信での切断判定にも引っかからない
            if (!tiles.empty()) {
                const Clock::time_point encodeStart = Clock::now();
                std::vector<std::vector<uint8_t>> packets =
                    EncodeTileBatches(frame, grid_, tiles, frameSeq, &encodeStats);
                for (std::vector<uint8_t>& packet : packets) {
                    SetPacketScreenId(&packet, screenId);
                }
                const Clock::time_point sendStart = Clock::now();
                stat_.encode.Add(sendStart - encodeStart);
                // 未確認の記録に積んでから送る。batch_ack が追いつくまで次のフレームは送らない
                if (!server.SendTileBatches(channel, packets, frameSeq)) {
                    return SessionEnd::kDisconnected;
                }
                NoteFrameSent();
                const Clock::time_point sent = Clock::now();
                stat_.send.Add(sent - sendStart);
                if (originTimed) {
                    stat_.total.Add(sent - originArrived);
                    stat_.endToEnd.Add(sent - originCaptured);
                }
            }
            if (!flowBlocked && keyframeThisFrame) {
                videoSession_.OnFullLosslessSent();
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
                if (!videoSession_.NeedsRefine() && HasSentScreen(previousFrame, grid_)) {
                    const Clock::time_point hashStart = Clock::now();
                    RefreshStaleHashes(previousFrame, grid_, &hashStale, &hashes);
                    stat_.hash.Add(Clock::now() - hashStart);
                    if (!server.Send(forScreen(BuildTileHashes(hashes, frameSeq)))) {
                        return SessionEnd::kDisconnected;
                    }
                }
            }

            // fps は画面を比べたか何か送った周回だけ数える（ping や統計のための起床は数えない）
            if (diffed || !tiles.empty()) {
                ++stat_.frames;
            }
        }

        ++frameSeq;
        stat_.changedTiles += changedCount;
        stat_.rawBytes += encodeStats.rawBytes;
        stat_.encodedBytes += encodeStats.encodedTileBytes;
        stat_.packetBytes += encodeStats.packetBytes;

        const auto statElapsed = now - lastStat;
        if (statElapsed >= kStatInterval) {
            const double seconds = std::chrono::duration<double>(statElapsed).count();
            const double ratio =
                stat_.encodedBytes > 0
                    ? static_cast<double>(stat_.rawBytes) / static_cast<double>(stat_.encodedBytes)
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
            if (sendsPing) {
                server.TakeRttStats(&rtt);
            }
            char rttText[48] = " rtt=-";
            if (rtt.count > 0) {
                std::snprintf(rttText, sizeof(rttText), " rtt=%.2fms(max %.2f)",
                              rtt.totalMs / static_cast<double>(rtt.count), rtt.maxMs);
            }
            // 流量制御。skipped: 見送ったフレーム数、unacked_max: 未確認の tile_batch の最大
            // （フレーム数とバイト数）
            FlowStats flow;
            channel.TakeFlowStats(&flow);
            char flowText[80];
            std::snprintf(flowText, sizeof(flowText), " skipped=%zu unacked_max=%zu(%.1f KiB)",
                          stat_.skippedFrames, flow.maxUnackedFrames,
                          static_cast<double>(flow.maxUnackedBytes) / 1024.0);
            // mode: この 1 秒に hevc_frame を送っていれば video、そうでなければ lossless
            // （動画モードの出入りが 1 秒の途中で起きても、送った実績で決める）。
            // idr: --video hevc のときだけ、その 1 秒で送った IDR フレーム数を出す
            // （--video off の出力形式は変えない）
            const char* modeText =
                (stat_.videoFrames > 0 || videoSession_.InVideoMode()) ? "video" : "lossless";
            char idrText[24] = "";
            if (config.video == VideoMode::kHevc) {
                std::snprintf(idrText, sizeof(idrText), " idr=%zu", stat_.idrCount);
            }
            // screen 0 は従来どおり [stat]/[lat]。それ以外の画面は [stat s1]/[lat s1] のように
            // 印を付ける（Logf の "screen N: " の接頭辞は付けない）
            const std::string tag =
                screenId_ == 0 ? std::string() : " s" + std::to_string(screenId_);
            char statLine[512];
            std::snprintf(
                statLine, sizeof(statLine),
                "[stat%s] fps=%.1f tiles=%.1f/%d sent=%.1f KiB/s ratio=%.2fx%s%s%s mode=%s%s%s\n",
                tag.c_str(), static_cast<double>(stat_.frames) / seconds,
                stat_.frames > 0
                    ? static_cast<double>(stat_.changedTiles) / static_cast<double>(stat_.frames)
                    : 0.0,
                grid_.TileCount(), static_cast<double>(stat_.packetBytes) / 1024.0 / seconds, ratio,
                captureText, rttText, flowText, modeText, idrText, idle ? " (idle)" : "");
            if (log_) {
                log_(statLine);
            }
            // 遅延の内訳（ミリ秒、平均(max 最大)）
            std::string latency = "[lat" + tag + "]";
            AppendTiming(&latency, "cap", stat_.captureLatency);
            AppendTiming(&latency, "wait", stat_.wait);
            AppendTiming(&latency, "diff", stat_.diff);
            AppendTiming(&latency, "enc", stat_.encode);
            AppendTiming(&latency, "send", stat_.send);
            AppendTiming(&latency, "total", stat_.total);
            AppendTiming(&latency, "e2e", stat_.endToEnd);
            AppendTiming(&latency, "hash", stat_.hash);
            if (log_) {
                log_(latency + "\n");
            }

            const double sentFps = static_cast<double>(stat_.frames) / seconds;
            const double sentKiBps = static_cast<double>(stat_.packetBytes) / 1024.0 / seconds;
            const double rttMs = rtt.count > 0 ? rtt.totalMs / static_cast<double>(rtt.count) : -1.0;
            const double totalMs = stat_.total.count > 0
                                       ? stat_.total.totalMs / static_cast<double>(stat_.total.count)
                                       : -1.0;
            const double encMs = stat_.encode.count > 0
                                     ? stat_.encode.totalMs / static_cast<double>(stat_.encode.count)
                                     : -1.0;
            if (stats_) {
                ScreenStats screenStats;
                screenStats.mode = modeText;
                screenStats.sentFps = sentFps;
                screenStats.sentKiBps = sentKiBps;
                screenStats.rttMs = rttMs;
                screenStats.totalLatencyMs = totalMs;
                screenStats.encodeLatencyMs = encMs;
                screenStats.idle = idle;
                stats_(screenStats);
            }

            lastStat = now;
            stat_ = StatCounters();
        }
    }
    return SessionEnd::kDisconnected;
}

}  // namespace qvdp
