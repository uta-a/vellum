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

// --width/--height（合成パターン・連番 PNG）の上限。config の width/height は u16
constexpr int kMaxScreenSize = 16384;
// キャプチャで送る画面の上限。Quest 側の config 検証（net_protocol.h の kMaxDimension と
// kMaxPixels）に合わせる。超える画面の config を送っても Quest は接続を切るだけなので送らない
constexpr int kMaxCaptureSize = 8192;
constexpr int64_t kMaxCapturePixels = 16ll * 1024 * 1024;
constexpr double kMaxFps = 240.0;

struct Options {
    int captureMonitor = -1;  // 0 以上ならそのモニタをキャプチャする（--list-monitors の index）
    bool captureCursor = true;
    bool listMonitors = false;
    std::string dir;  // 空なら合成パターン
    qvdp::SyntheticScenario scenario = qvdp::SyntheticScenario::kTyping;
    int width = kDefaultWidth;
    int height = kDefaultHeight;
    double fps = kDefaultFps;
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
        "  --dir <path>        show the PNG sequence in <path> (sorted by file name)\n"
        "  --synthetic         draw a synthetic screen instead (default)\n"
        "  --scenario <name>   idle | typing | window | full (default: typing)\n"
        "  --width <n>         screen width (default: %d; ignored with --capture)\n"
        "  --height <n>        screen height (default: %d; ignored with --capture)\n"
        "  --fps <n>           frames per second (default: %.0f)\n"
        "  --port <n>          TCP port (default: %u)\n"
        "  --bind <addr>       IPv4 address to listen on (default: 127.0.0.1)\n"
        "  --help              show this message\n",
        kDefaultWidth, kDefaultHeight, kDefaultFps, static_cast<unsigned>(kDefaultPort));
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
    const auto period = std::chrono::duration_cast<Clock::duration>(
        std::chrono::duration<double>(1.0 / options.fps));

    uint16_t frameSeq = 0;
    int frameIndex = 0;
    bool keyframe = true;  // 接続直後は全タイル
    std::vector<uint32_t> hashes;
    std::vector<uint32_t> previousHashes;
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

    size_t statFrames = 0;
    size_t statChangedTiles = 0;
    size_t statRawBytes = 0;
    size_t statEncodedBytes = 0;
    size_t statPacketBytes = 0;

    while (server.Connected()) {
        std::this_thread::sleep_until(nextFrame);
        const Clock::time_point now = Clock::now();
        nextFrame += period;
        // 遅れたぶんを取り返そうとして詰めて送らない
        if (nextFrame < now) {
            nextFrame = now;
        }

        const std::vector<uint8_t>& frame = source.Frame(frameIndex++);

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
            if (configSent && now - lastHashes >= kHashInterval) {
                lastHashes = now;
                if (!server.Send(qvdp::BuildTileHashes(previousHashes, frameSeq))) {
                    return SessionEnd::kDisconnected;
                }
            }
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
            previousHashes.clear();
            resized = true;
        }

        // キャプチャは画面が変わったときしか更新されない。内容が同じならハッシュは前回のまま使える
        // （向きが変わってタイル数が同じ、という場合に備えて resized も見る）
        if (source.Updated() || resized ||
            hashes.size() != static_cast<size_t>(grid.TileCount())) {
            qvdp::HashAllTiles(frame, grid, &hashes);
        }

        std::vector<qvdp::TileIndex> resendTiles;
        bool resendAll = false;
        server.TakeResendRequests(&resendTiles, &resendAll);

        size_t changedCount = 0;
        qvdp::CollectTiles(grid, hashes, previousHashes, keyframe, resendTiles, resendAll, &marks,
                           &tiles, &changedCount);
        keyframe = false;
        previousHashes = hashes;

        // 変化がなければ tile_batch は送らない。その間も tile_hashes は送り続けるので、
        // クライアントは取りこぼしを検出でき、無通信での切断判定にも引っかからない
        qvdp::EncodeStats encodeStats;
        if (!tiles.empty()) {
            for (const std::vector<uint8_t>& packet :
                 qvdp::EncodeTileBatches(frame, grid, tiles, frameSeq, &encodeStats)) {
                if (!server.Send(packet)) {
                    return SessionEnd::kDisconnected;
                }
            }
        }
        // 再送要求に応えたフレームも「送っている」ので idle にはしない
        if (encodeStats.tileCount > 0) {
            lastChange = now;
        }

        if (now - lastHashes >= kHashInterval) {
            lastHashes = now;
            if (!server.Send(qvdp::BuildTileHashes(hashes, frameSeq))) {
                return SessionEnd::kDisconnected;
            }
        }

        ++frameSeq;
        ++statFrames;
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
            char captureText[96] = "";
            qvdp::CaptureStats capture;
            if (source.TakeCaptureStats(&capture)) {
                std::snprintf(captureText, sizeof(captureText),
                              " cap=%.1f readback=%.2fms(max %.2f)",
                              static_cast<double>(capture.arrivedFrames) / seconds,
                              capture.readbacks > 0
                                  ? capture.readbackMs / static_cast<double>(capture.readbacks)
                                  : 0.0,
                              capture.readbackMaxMs);
            }
            std::printf("[stat] fps=%.1f tiles=%.1f/%d sent=%.1f KiB/s ratio=%.2fx%s%s\n",
                        static_cast<double>(statFrames) / seconds,
                        statFrames > 0 ? static_cast<double>(statChangedTiles) /
                                             static_cast<double>(statFrames)
                                       : 0.0,
                        grid.TileCount(), static_cast<double>(statPacketBytes) / 1024.0 / seconds,
                        ratio, captureText, idle ? " (idle)" : "");
            std::fflush(stdout);

            lastStat = now;
            statFrames = 0;
            statChangedTiles = 0;
            statRawBytes = 0;
            statEncodedBytes = 0;
            statPacketBytes = 0;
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

    std::unique_ptr<qvdp::FrameSource> source;
    if (options.captureMonitor >= 0) {
        std::string error;
        qvdp::CaptureLimits limits;
        limits.maxDimension = kMaxCaptureSize;
        limits.maxPixels = kMaxCapturePixels;
        source = qvdp::OpenCaptureSource(options.captureMonitor, options.captureCursor, limits,
                                         &error);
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

    std::printf("screen: %dx%d tiles=%dx%d (%d) fps=%.1f\n", grid.width, grid.height, grid.tilesX,
                grid.tilesY, grid.TileCount(), options.fps);

    qvdp::Server server;
    std::string error;
    if (!server.Start(options.port, options.bindAddress, grid, &error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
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
