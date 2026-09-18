// windows.h の min/max マクロが std::min とぶつかるので止める
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <timeapi.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "address.h"
#include "encoder.h"
#include "frame_source.h"
#include "protocol.h"
#include "server.h"
#include "tiles.h"

// PC 側サーバー。実モニタのキャプチャ（フェーズ3）、連番 PNG、合成パターンのいずれかを
// 画面内容として QVDP v1（docs/protocol.md）で送る。

namespace {

using Clock = std::chrono::steady_clock;

constexpr int kDefaultWidth = 1280;
constexpr int kDefaultHeight = 800;
constexpr uint16_t kDefaultPort = 9631;
constexpr double kDefaultFps = 10.0;
constexpr auto kHashInterval = std::chrono::seconds(5);  // tile_hashes の間隔
// これだけ送るものがない状態が続いたら統計行に (idle) を出す。送信の可否は
// 変化タイルの有無だけで決まる（docs/protocol.md のとおり tile_hashes は止めない）
constexpr auto kIdleThreshold = std::chrono::seconds(3);
constexpr auto kStatInterval = std::chrono::seconds(1);
constexpr auto kPingInterval = std::chrono::seconds(1);  // 遅延計測の ping の間隔
// resend_req に応える間隔の下限。count=0 を連打されても全画面の送信が上限なく回らないようにする
constexpr auto kResendInterval = std::chrono::milliseconds(10);

// --width/--height（合成パターン・連番 PNG）の上限。config の width/height は u16
constexpr int kMaxScreenSize = 16384;
// キャプチャで送る画面の上限。Quest 側の config 検証（net_protocol.h の kMaxDimension と
// kMaxPixels）に合わせる。超える画面の config を送っても Quest は接続を切るだけなので送らない
constexpr int kMaxCaptureSize = 8192;
constexpr int64_t kMaxCapturePixels = 16ll * 1024 * 1024;
constexpr double kMaxFps = 240.0;
// キャプチャで --fps を指定しなかったときの上限。フレームはこれより速くは処理しない
constexpr double kDefaultCaptureMaxFps = 120.0;

struct Options {
    int captureMonitor = -1;  // 0 以上ならそのモニタをキャプチャする（--list-monitors の index）
    bool captureCursor = true;
    bool dirtyRegions = false;  // WGC の変化領域だけを読み戻す（取りこぼしうるので既定は使わない）
    bool listMonitors = false;
    std::string dir;  // 空なら合成パターン
    qvdp::SyntheticScenario scenario = qvdp::SyntheticScenario::kTyping;
    int width = kDefaultWidth;
    int height = kDefaultHeight;
    double fps = kDefaultFps;
    // キャプチャはフレームの到着で回し、fps はその上限にする（未指定なら kDefaultCaptureMaxFps）
    bool fpsSpecified = false;
    uint16_t port = kDefaultPort;
    // 既定は USB（adb reverse）で使う前提のループバック。LAN に出すときは --bind で明示する
    std::string bindAddress = "127.0.0.1";
};

void PrintUsage() {
    std::printf(
        "vellum-server - QVDP v1 test server\n"
        "\n"
        "usage: vellum-server [options]\n"
        "  --capture [index]   capture a monitor (default index: 0 = primary)\n"
        "  --list-monitors     list monitors with their index and exit\n"
        "  --no-cursor         do not draw the mouse cursor into the capture\n"
        "  --dirty-regions     read back only the regions Windows reports as changed\n"
        "                      (faster; changes Windows does not report are caught\n"
        "                      by a full readback within 5 s)\n"
        "  --dir <path>        show the PNG sequence in <path> (sorted by file name)\n"
        "  --synthetic         draw a synthetic screen instead (default)\n"
        "  --scenario <name>   idle | typing | window | full (default: typing)\n"
        "  --width <n>         screen width (default: %d; ignored with --capture)\n"
        "  --height <n>        screen height (default: %d; ignored with --capture)\n"
        "  --fps <n>           frames per second (default: %.0f);\n"
        "                      with --capture, an upper limit (default: %.0f)\n"
        "  --port <n>          TCP port (default: %u)\n"
        "  --bind <addr>       IPv4 address to listen on (default: 127.0.0.1)\n"
        "  --help              show this message\n",
        kDefaultWidth, kDefaultHeight, kDefaultFps, kDefaultCaptureMaxFps,
        static_cast<unsigned>(kDefaultPort));
}

// 整数の引数を読む。数値でない・範囲外なら false
bool ParseInt(const char* text, long min, long max, long* value) {
    char* end = nullptr;
    errno = 0;
    const long parsed = std::strtol(text, &end, 10);
    if (end == text || *end != '\0' || errno == ERANGE || parsed < min || parsed > max) {
        return false;
    }
    *value = parsed;
    return true;
}

bool ParseDouble(const char* text, double min, double max, double* value) {
    char* end = nullptr;
    errno = 0;
    const double parsed = std::strtod(text, &end);
    if (end == text || *end != '\0' || errno == ERANGE || !(parsed >= min) || !(parsed <= max)) {
        return false;
    }
    *value = parsed;
    return true;
}

// 引数を読む。使い方が違えば false（呼び出し側で終了する）
bool ParseArgs(int argc, char** argv, Options* options, bool* showHelp) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        const bool hasValue = i + 1 < argc;
        long number = 0;
        if (arg == "--help" || arg == "-h") {
            *showHelp = true;
            return true;
        } else if (arg == "--list-monitors") {
            options->listMonitors = true;
        } else if (arg == "--capture") {
            // index は省略できる。次の引数が "-" で始まらなければ index とみなす
            options->captureMonitor = 0;
            options->dir.clear();
            if (hasValue && argv[i + 1][0] != '-') {
                if (!ParseInt(argv[++i], 0, 255, &number)) {
                    std::fprintf(stderr, "invalid monitor index: %s\n", argv[i]);
                    return false;
                }
                options->captureMonitor = static_cast<int>(number);
            }
        } else if (arg == "--no-cursor") {
            options->captureCursor = false;
        } else if (arg == "--dirty-regions") {
            options->dirtyRegions = true;
        } else if (arg == "--synthetic") {
            options->captureMonitor = -1;
            options->dir.clear();
        } else if (arg == "--dir" && hasValue) {
            options->captureMonitor = -1;
            options->dir = argv[++i];
        } else if (arg == "--scenario" && hasValue) {
            if (!qvdp::ParseSyntheticScenario(argv[++i], &options->scenario)) {
                std::fprintf(stderr, "unknown scenario: %s\n", argv[i]);
                return false;
            }
        } else if (arg == "--width" && hasValue) {
            // config の width/height は u16、タイル座標も u16 なので上限を切る
            if (!ParseInt(argv[++i], 1, kMaxScreenSize, &number)) {
                std::fprintf(stderr, "invalid width: %s\n", argv[i]);
                return false;
            }
            options->width = static_cast<int>(number);
        } else if (arg == "--height" && hasValue) {
            if (!ParseInt(argv[++i], 1, kMaxScreenSize, &number)) {
                std::fprintf(stderr, "invalid height: %s\n", argv[i]);
                return false;
            }
            options->height = static_cast<int>(number);
        } else if (arg == "--fps" && hasValue) {
            if (!ParseDouble(argv[++i], 0.1, kMaxFps, &options->fps)) {
                std::fprintf(stderr, "invalid fps: %s\n", argv[i]);
                return false;
            }
            options->fpsSpecified = true;
        } else if (arg == "--port" && hasValue) {
            if (!ParseInt(argv[++i], 1, 65535, &number)) {
                std::fprintf(stderr, "invalid port: %s\n", argv[i]);
                return false;
            }
            options->port = static_cast<uint16_t>(number);
        } else if (arg == "--bind" && hasValue) {
            // 形式の検証は Server::Start の inet_pton に任せる
            options->bindAddress = argv[++i];
        } else {
            std::fprintf(stderr, "unknown or incomplete option: %s\n", arg.c_str());
            return false;
        }
    }
    return true;
}

// プロセスのタイマー分解能を 1ms にする。既定（約 15.6ms）のままだと、fps の上限や --fps の周期の
// sleep_until が最大 15ms ほど寝過ごし、届いたフレームの処理がそのぶん遅れる（実測）
struct TimerResolution {
    TimerResolution() : ok(timeBeginPeriod(1) == TIMERR_NOERROR) {}
    ~TimerResolution() {
        if (ok) {
            timeEndPeriod(1);
        }
    }
    TimerResolution(const TimerResolution&) = delete;
    TimerResolution& operator=(const TimerResolution&) = delete;
    const bool ok;
};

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

// tile_hashes を送る直前に、溜まった印（stale）のタイルだけハッシュを計算し直して印を消す。
// 印は変化したタイルに付け、送信の前後では FNV-1a を回さない（フレームの遅延に乗せない）
void RefreshStaleHashes(const std::vector<uint8_t>& frame, const qvdp::TileGrid& grid,
                        std::vector<uint8_t>* stale, std::vector<uint32_t>* hashes) {
    qvdp::HashMarkedTiles(frame, grid, *stale, hashes);
    std::fill(stale->begin(), stale->end(), static_cast<uint8_t>(0));
}

std::vector<uint8_t> MakeConfig(const qvdp::TileGrid& grid, uint16_t frameSeq) {
    return qvdp::BuildConfig(static_cast<uint16_t>(grid.width), static_cast<uint16_t>(grid.height),
                             static_cast<uint16_t>(grid.tileSize),
                             static_cast<uint16_t>(grid.tilesX),
                             static_cast<uint16_t>(grid.tilesY), frameSeq);
}

enum class SessionEnd {
    kDisconnected,  // 次のクライアントを待つ
    kSourceFailed,  // 画面の出どころが復旧不能。プロセスを終える
};

// 1 クライアントぶんの送信ループ。切断したら戻る
SessionEnd RunSession(qvdp::Server& server, qvdp::FrameSource& source, const Options& options) {
    // キャプチャはフレームが届いたら直ちに処理する（fps は上限。--fps がなければ
    // kDefaultCaptureMaxFps）。合成パターンと連番 PNG は --fps の周期で回す
    const bool frameDriven = source.FrameDriven();
    const double fps = frameDriven && !options.fpsSpecified ? kDefaultCaptureMaxFps : options.fps;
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
    std::vector<uint8_t> changed;
    std::vector<uint8_t> candidates;
    std::vector<qvdp::PixelRect> dirtyRects;
    std::vector<uint8_t> marks;
    std::vector<qvdp::TileIndex> tiles;

    // 画面サイズはキャプチャ対象の解像度で決まり、接続中にも変わりうる。
    // config は最初のフレームで送る（ソースが送れる状態になるまでは送らない）
    qvdp::TileGrid grid;
    bool configSent = false;
    // 最後にログに出した「送れない理由」。同じ理由を毎フレーム出さない
    std::string unavailableReason;

    const Clock::time_point start = Clock::now();
    Clock::time_point nextFrame = start;
    Clock::time_point lastHashes = start;
    Clock::time_point lastChange = start;
    Clock::time_point lastStat = start;
    Clock::time_point lastPing = start - kPingInterval;  // config の直後に 1 回目を送る
    Clock::time_point lastResend = start - kResendInterval;
    // kResendInterval の間隔待ちで再送要求を取り出さなかった。次の起床時刻に含める
    bool resendDeferred = false;

    size_t statFrames = 0;
    size_t statChangedTiles = 0;
    size_t statRawBytes = 0;
    size_t statEncodedBytes = 0;
    size_t statPacketBytes = 0;
    // 遅延の内訳。cap: フレームの合成（SystemRelativeTime）から処理開始まで、
    // wait: FrameArrived から処理開始まで、diff: 差分検出、enc: 圧縮、send: 送信、
    // total: FrameArrived から送信完了まで、e2e: 合成から送信完了まで（total と e2e は送ったフレームだけ）、
    // hash: tile_hashes の直前に、溜まったタイルのハッシュを計算し直した時間（5 秒に 1 回）
    TimingStat statCaptureLatency;
    TimingStat statWait;
    TimingStat statDiff;
    TimingStat statEncode;
    TimingStat statSend;
    TimingStat statTotal;
    TimingStat statEndToEnd;
    TimingStat statHash;

    while (server.Connected()) {
        // 上限の fps を超えないよう、前にフレームを処理してから 1 周期は空ける
        std::this_thread::sleep_until(nextFrame);
        if (frameDriven) {
            // フレームが届くまで待つ。tile_hashes・統計・ping（config の後だけ）・後回しにした
            // 再送要求の時刻には起きる。再送要求の到着と切断は受信スレッドが Wake で起こす
            Clock::time_point deadline =
                std::min(lastHashes + kHashInterval, lastStat + kStatInterval);
            if (configSent) {
                deadline = std::min(deadline, lastPing + kPingInterval);
            }
            if (resendDeferred) {
                deadline = std::min(deadline, lastResend + kResendInterval);
            }
            source.WaitForFrame(deadline);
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

        const std::vector<uint8_t>& frame = source.Frame(frameIndex++);
        // 上限の間隔はフレームを処理したときだけ数える（届かない間の起床では進めない）
        if (frameDriven && source.Updated()) {
            nextFrame = now + period;
        }

        const qvdp::SourceState state = source.State();
        if (state == qvdp::SourceState::kFailed) {
            std::printf("%s\n", source.StateReason().c_str());
            std::fflush(stdout);
            return SessionEnd::kSourceFailed;
        }
        if (state == qvdp::SourceState::kUnavailable) {
            // モニタが外れた、画面サイズが Quest の上限を超えた等。config と tile_batch は送らない。
            // config を送った後なら、Quest が持っている最後の画面のハッシュで生存確認だけ続ける
            // （止めると 15 秒で切断される）。再送要求は溜めておき、送れるようになってから応える
            const std::string reason = source.StateReason();
            if (reason != unavailableReason) {
                std::printf("screen unavailable: %s; not sending tiles\n", reason.c_str());
                std::fflush(stdout);
                unavailableReason = reason;
            }
            // config を送る前でも時刻は進める（WaitForFrame の起床時刻が過去のまま空回りしない）
            if (now - lastHashes >= kHashInterval) {
                lastHashes = now;
                if (configSent) {
                    RefreshStaleHashes(previousFrame, grid, &hashStale, &hashes);
                    if (!server.Send(qvdp::BuildTileHashes(hashes, frameSeq))) {
                        return SessionEnd::kDisconnected;
                    }
                }
            }
            lastStat = now;  // 統計は出さない。止まっている間を統計に混ぜない
            resendDeferred = false;  // 再送要求は送れるようになってから応える
            continue;
        }
        if (!unavailableReason.empty()) {
            std::printf("screen available again\n");
            std::fflush(stdout);
            unavailableReason.clear();
            lastStat = now;  // 止まっていた間を統計に混ぜない
        }

        // 最初のフレームか、解像度が変わった。config を送ってから全タイルを送る
        // （Quest は内容の違う config を受けるとスワップチェーンとタイル管理を作り直す）
        bool resized = false;
        if (!configSent || source.Width() != grid.width || source.Height() != grid.height) {
            grid = qvdp::MakeTileGrid(source.Width(), source.Height());
            server.SetGrid(grid);
            if (configSent) {
                std::printf("screen resized: %dx%d tiles=%dx%d (%d)\n", grid.width, grid.height,
                            grid.tilesX, grid.tilesY, grid.TileCount());
                std::fflush(stdout);
            }
            if (!server.Send(MakeConfig(grid, frameSeq))) {
                return SessionEnd::kDisconnected;
            }
            configSent = true;
            keyframe = true;
            // 前の画面と比べず、全タイルを変化扱いにしてハッシュも作り直す
            previousFrame.clear();
            hashStale.assign(static_cast<size_t>(grid.TileCount()), 1);
            resized = true;
        }

        qvdp::FrameTiming timing;
        const bool timed = source.LastFrameTiming(&timing);
        if (timed) {
            statCaptureLatency.Add(now - timing.captured);
            statWait.Add(now - timing.arrived);
        }

        // 差分検出。前に送った画面と memcmp で比べる。キャプチャは画面が変わったときしか
        // 更新されないので、更新がなければ比べない。変化領域が分かればそのタイルだけを比べる
        const Clock::time_point diffStart = Clock::now();
        bool diffed = false;
        if (source.Updated() || resized || previousFrame.size() != frame.size()) {
            candidates.clear();
            if (!resized && source.DirtyRects(&dirtyRects)) {
                qvdp::MarkTilesInRects(grid, dirtyRects, &candidates);
            }
            qvdp::UpdateChangedTiles(frame, grid, candidates, &previousFrame, &changed);
            for (size_t i = 0; i < changed.size() && i < hashStale.size(); ++i) {
                hashStale[i] |= changed[i];
            }
            diffed = true;
        } else {
            changed.assign(static_cast<size_t>(grid.TileCount()), 0);
        }

        // 再送要求は kResendInterval に 1 回だけ取り出す。残りは受信スレッド側に溜まったまま
        std::vector<qvdp::TileIndex> resendTiles;
        bool resendAll = false;
        if (now - lastResend >= kResendInterval) {
            server.TakeResendRequests(&resendTiles, &resendAll);
            if (resendAll || !resendTiles.empty()) {
                lastResend = now;
            }
            resendDeferred = false;
        } else {
            resendDeferred = true;
        }

        size_t changedCount = 0;
        qvdp::CollectTiles(grid, changed, keyframe, resendTiles, resendAll, &marks, &tiles,
                           &changedCount);
        keyframe = false;
        if (diffed) {
            statDiff.Add(Clock::now() - diffStart);
        }

        // 変化がなければ tile_batch は送らない。その間も tile_hashes は送り続けるので、
        // クライアントは取りこぼしを検出でき、無通信での切断判定にも引っかからない
        qvdp::EncodeStats encodeStats;
        if (!tiles.empty()) {
            const Clock::time_point encodeStart = Clock::now();
            const std::vector<std::vector<uint8_t>> packets =
                qvdp::EncodeTileBatches(frame, grid, tiles, frameSeq, &encodeStats);
            const Clock::time_point sendStart = Clock::now();
            statEncode.Add(sendStart - encodeStart);
            for (const std::vector<uint8_t>& packet : packets) {
                if (!server.Send(packet)) {
                    return SessionEnd::kDisconnected;
                }
            }
            const Clock::time_point sent = Clock::now();
            statSend.Add(sent - sendStart);
            if (timed) {
                statTotal.Add(sent - timing.arrived);
                statEndToEnd.Add(sent - timing.captured);
            }
        }

        // 再送要求に応えたフレームも「送っている」ので idle にはしない
        if (encodeStats.tileCount > 0) {
            lastChange = now;
        }

        if (now - lastHashes >= kHashInterval) {
            lastHashes = now;
            const Clock::time_point hashStart = Clock::now();
            RefreshStaleHashes(previousFrame, grid, &hashStale, &hashes);
            statHash.Add(Clock::now() - hashStart);
            if (!server.Send(qvdp::BuildTileHashes(hashes, frameSeq))) {
                return SessionEnd::kDisconnected;
            }
        }

        ++frameSeq;
        // fps は画面を比べたか何か送った周回だけ数える（ping や統計のための起床は数えない）
        if (diffed || !tiles.empty()) {
            ++statFrames;
        }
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
            qvdp::CaptureStats capture;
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
            qvdp::RttStats rtt;
            server.TakeRttStats(&rtt);
            char rttText[48] = " rtt=-";
            if (rtt.count > 0) {
                std::snprintf(rttText, sizeof(rttText), " rtt=%.2fms(max %.2f)",
                              rtt.totalMs / static_cast<double>(rtt.count), rtt.maxMs);
            }
            std::printf("[stat] fps=%.1f tiles=%.1f/%d sent=%.1f KiB/s ratio=%.2fx%s%s%s\n",
                        static_cast<double>(statFrames) / seconds,
                        statFrames > 0 ? static_cast<double>(statChangedTiles) /
                                             static_cast<double>(statFrames)
                                       : 0.0,
                        grid.TileCount(), static_cast<double>(statPacketBytes) / 1024.0 / seconds,
                        ratio, captureText, rttText, idle ? " (idle)" : "");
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
            std::printf("%s\n", latency.c_str());
            std::fflush(stdout);

            lastStat = now;
            statFrames = 0;
            statChangedTiles = 0;
            statRawBytes = 0;
            statEncodedBytes = 0;
            statPacketBytes = 0;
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

}  // namespace

int main(int argc, char** argv) {
    Options options;
    bool showHelp = false;
    if (!ParseArgs(argc, argv, &options, &showHelp)) {
        return 2;
    }
    if (showHelp) {
        PrintUsage();
        return 0;
    }

    if (options.listMonitors) {
        std::vector<qvdp::MonitorInfo> monitors;
        std::string error;
        if (!qvdp::ListMonitors(&monitors, &error)) {
            std::fprintf(stderr, "%s\n", error.c_str());
            return 1;
        }
        for (size_t i = 0; i < monitors.size(); ++i) {
            std::printf("%zu: %s %dx%d%s\n", i, monitors[i].deviceName.c_str(),
                        monitors[i].width, monitors[i].height,
                        monitors[i].primary ? " (primary)" : "");
        }
        return 0;
    }

    const TimerResolution timerResolution;
    std::unique_ptr<qvdp::FrameSource> source;
    if (options.captureMonitor >= 0) {
        std::string error;
        qvdp::CaptureLimits limits;
        limits.maxDimension = kMaxCaptureSize;
        limits.maxPixels = kMaxCapturePixels;
        source = qvdp::OpenCaptureSource(options.captureMonitor, options.captureCursor,
                                         options.dirtyRegions, limits, &error);
        if (source == nullptr) {
            std::fprintf(stderr, "%s\n", error.c_str());
            return 1;
        }
        std::printf("source: capture monitor %d%s\n", options.captureMonitor,
                    options.captureCursor ? "" : " (no cursor)");
    } else if (!options.dir.empty()) {
        std::string error;
        source = qvdp::OpenDirectorySource(options.dir, options.width, options.height, &error);
        if (source == nullptr) {
            std::fprintf(stderr, "%s\n", error.c_str());
            return 1;
        }
        std::printf("source: %s\n", options.dir.c_str());
    } else {
        source = qvdp::OpenSyntheticSource(options.width, options.height, options.scenario);
        std::printf("source: synthetic (%s)\n", qvdp::SyntheticScenarioName(options.scenario));
    }

    // 画面サイズはソースが決める（キャプチャならモニタの解像度）
    const qvdp::TileGrid grid = qvdp::MakeTileGrid(source->Width(), source->Height());

    char fpsText[48];
    if (!source->FrameDriven()) {
        std::snprintf(fpsText, sizeof(fpsText), "fps=%.1f", options.fps);
    } else {
        std::snprintf(fpsText, sizeof(fpsText), "on frame arrival (max %.1f fps)",
                      options.fpsSpecified ? options.fps : kDefaultCaptureMaxFps);
    }
    std::printf("screen: %dx%d tiles=%dx%d (%d) %s\n", grid.width, grid.height, grid.tilesX,
                grid.tilesY, grid.TileCount(), fpsText);

    qvdp::Server server;
    std::string error;
    if (!server.Start(options.port, options.bindAddress, grid, &error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    // フレームの到着を待っている間に再送要求や切断があったら、次のフレームを待たずに起きる。
    // server は source より先に壊れる（受信スレッドも Server のデストラクタで止まる）
    qvdp::FrameSource* const waiter = source.get();
    server.SetWakeNotifier([waiter] { waiter->Wake(); });
    std::printf("listening on %s:%u (Ctrl+C to stop)\n", options.bindAddress.c_str(),
                static_cast<unsigned>(options.port));
    // QVDP は平文で認証もない（docs/protocol.md の信頼境界）。ループバック以外に出すときは
    // 同じネットワークの誰でも画面を見られるので、はっきり出しておく
    if (!qvdp::IsLoopbackAddress(options.bindAddress)) {
        std::printf(
            "WARNING: serving the screen without authentication or encryption on %s:%u\n",
            options.bindAddress.c_str(), static_cast<unsigned>(options.port));
    }
    std::fflush(stdout);

    // 単一クライアント。切れたら次の接続を待つ
    while (true) {
        const qvdp::AcceptResult result = server.WaitForClient(&error);
        if (result == qvdp::AcceptResult::kFatal) {
            std::fprintf(stderr, "%s\n", error.c_str());
            return 1;
        }
        if (result == qvdp::AcceptResult::kRetry) {
            // 繋ぐ直前に切られた、資源が一時的に足りない等。listen は生きているので待ち直す
            std::fprintf(stderr, "%s; retrying\n", error.c_str());
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            continue;
        }
        const SessionEnd end = RunSession(server, *source, options);
        server.Disconnect();
        if (end == SessionEnd::kSourceFailed) {
            return 1;
        }
        std::printf("client disconnected; waiting for the next one\n");
        std::fflush(stdout);
    }
}
