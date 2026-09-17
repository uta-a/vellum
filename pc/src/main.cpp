#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "encoder.h"
#include "frame_source.h"
#include "protocol.h"
#include "server.h"
#include "tiles.h"

// フェーズ2 の PC 側テストサーバー。キャプチャはまだ書かず、連番 PNG か合成パターンを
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

constexpr int kMaxScreenSize = 16384;
constexpr double kMaxFps = 240.0;

struct Options {
    std::string dir;  // 空なら合成パターン
    qvdp::SyntheticScenario scenario = qvdp::SyntheticScenario::kTyping;
    int width = kDefaultWidth;
    int height = kDefaultHeight;
    double fps = kDefaultFps;
    uint16_t port = kDefaultPort;
    std::string bindAddress = "0.0.0.0";
};

void PrintUsage() {
    std::printf(
        "vellum-server - QVDP v1 test server\n"
        "\n"
        "usage: vellum-server [options]\n"
        "  --dir <path>        show the PNG sequence in <path> (sorted by file name)\n"
        "  --synthetic         draw a synthetic screen instead (default)\n"
        "  --scenario <name>   idle | typing | window | full (default: typing)\n"
        "  --width <n>         screen width (default: %d)\n"
        "  --height <n>        screen height (default: %d)\n"
        "  --fps <n>           frames per second (default: %.0f)\n"
        "  --port <n>          TCP port (default: %u)\n"
        "  --bind <addr>       IPv4 address to listen on (default: 0.0.0.0)\n"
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
        } else if (arg == "--synthetic") {
            options->dir.clear();
        } else if (arg == "--dir" && hasValue) {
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

// 1 クライアントぶんの送信ループ。切断したら戻る
void RunSession(qvdp::Server& server, qvdp::FrameSource& source, const qvdp::TileGrid& grid,
                const Options& options) {
    const auto period = std::chrono::duration_cast<Clock::duration>(
        std::chrono::duration<double>(1.0 / options.fps));

    uint16_t frameSeq = 0;
    int frameIndex = 0;
    bool keyframe = true;  // 接続直後は全タイル
    std::vector<uint32_t> hashes;
    std::vector<uint32_t> previousHashes;
    std::vector<uint8_t> marks;
    std::vector<qvdp::TileIndex> tiles;

    // config は接続直後に必ず送る
    if (!server.Send(qvdp::BuildConfig(static_cast<uint16_t>(grid.width),
                                       static_cast<uint16_t>(grid.height),
                                       static_cast<uint16_t>(grid.tileSize),
                                       static_cast<uint16_t>(grid.tilesX),
                                       static_cast<uint16_t>(grid.tilesY), frameSeq))) {
        return;
    }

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
        qvdp::HashAllTiles(frame, grid, &hashes);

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
                    return;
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
                return;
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
            std::printf("[stat] fps=%.1f tiles=%.1f/%d sent=%.1f KiB/s ratio=%.2fx%s\n",
                        static_cast<double>(statFrames) / seconds,
                        statFrames > 0 ? static_cast<double>(statChangedTiles) /
                                             static_cast<double>(statFrames)
                                       : 0.0,
                        grid.TileCount(), static_cast<double>(statPacketBytes) / 1024.0 / seconds,
                        ratio, idle ? " (idle)" : "");
            std::fflush(stdout);

            lastStat = now;
            statFrames = 0;
            statChangedTiles = 0;
            statRawBytes = 0;
            statEncodedBytes = 0;
            statPacketBytes = 0;
        }
    }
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

    const qvdp::TileGrid grid = qvdp::MakeTileGrid(options.width, options.height);

    std::unique_ptr<qvdp::FrameSource> source;
    if (!options.dir.empty()) {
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
    // QVDP は平文で認証もない（docs/protocol.md の信頼境界）。毎回はっきり出しておく
    std::printf("WARNING: serving the screen without authentication or encryption on %s:%u\n",
                options.bindAddress.c_str(), static_cast<unsigned>(options.port));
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
        RunSession(server, *source, grid, options);
        server.Disconnect();
        std::printf("client disconnected; waiting for the next one\n");
        std::fflush(stdout);
    }
}
