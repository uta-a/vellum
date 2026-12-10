#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "frame_source.h"
#include "ipc_server.h"
#include "multi_screen.h"
#include "server_runner.h"

// PC 側サーバー（CLI）。サーバー本体は server_runner.{h,cpp} にライブラリ化してあり、
// vellum（GUI、pc/gui）と共有する。ここでは引数を qvdp::ServerConfig に詰めて
// ServerRunner::Start()/Join() を呼ぶだけで、出力・引数は従来の vellum-server と変わらない。

namespace {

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

void PrintUsage() {
    std::printf(
        "vellum-server - QVDP v1 test server\n"
        "\n"
        "usage: vellum-server [options]\n"
        "  --capture [index]   capture a monitor (default index: 0 = primary).\n"
        "                      a comma-separated list (e.g. 1,2; at most 3) sends several\n"
        "                      monitors; the first one is screen 0\n"
        "  --list-monitors     list monitors with their index and exit\n"
        "  --no-cursor         do not draw the mouse cursor into the capture\n"
        "  --dirty-regions     read back only the regions Windows reports as changed\n"
        "                      (faster; changes Windows does not report are caught\n"
        "                      by a full readback within 5 s)\n"
        "  --dir <path>        show the PNG sequence in <path> (sorted by file name)\n"
        "  --synthetic         draw a synthetic screen instead (default)\n"
        "  --scenario <name>   idle | typing | window | full | burst (default: typing)\n"
        "  --width <n>         screen width (default: %d; ignored with --capture)\n"
        "  --height <n>        screen height (default: %d; ignored with --capture)\n"
        "  --fps <n>           frames per second (default: %.0f);\n"
        "                      with --capture, an upper limit (default: %.0f)\n"
        "  --port <n>          TCP port (default: %u)\n"
        "  --bind <addr>       IPv4 address to listen on (default: 127.0.0.1)\n"
        "  --video <mode>      hevc | off (default: hevc). hevc sends the full screen as\n"
        "                      HEVC video; it needs an AMD GPU with AMF support and falls\n"
        "                      back to lossless tile_batch if the encoder cannot be created.\n"
        "                      off sends lossless tile diffs only\n"
        "  --video-bitrate <n> HEVC target bitrate in Mbps (default: %d)\n"
        "  --audio             stream system loopback audio (48kHz stereo PCM)\n"
        "  --ipc               run in NDJSON IPC mode on stdin/stdout (for Desktop UI)\n"
        "  --help              show this message\n",
        qvdp::kDefaultWidth, qvdp::kDefaultHeight, qvdp::kDefaultFps, qvdp::kDefaultCaptureMaxFps,
        static_cast<unsigned>(qvdp::kDefaultPort), qvdp::kDefaultVideoBitrateMbps);
}

// 引数を読む。使い方が違えば false（呼び出し側で終了する）
bool ParseArgs(int argc, char** argv, qvdp::ServerConfig* config, bool* listMonitors,
               bool* ipcMode, bool* showHelp) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        const bool hasValue = i + 1 < argc;
        long number = 0;
        if (arg == "--help" || arg == "-h") {
            *showHelp = true;
            return true;
        } else if (arg == "--ipc") {
            *ipcMode = true;
        } else if (arg == "--list-monitors") {
            *listMonitors = true;
        } else if (arg == "--capture") {
            // index は省略できる。次の引数が "-" で始まらなければ index（カンマ区切りの一覧。
            // 書いた順に screen 0, 1, 2）とみなす
            config->captureMonitors = {0};
            config->dir.clear();
            if (hasValue && argv[i + 1][0] != '-') {
                std::string listError;
                if (!qvdp::ParseCaptureList(argv[++i], &config->captureMonitors, &listError)) {
                    std::fprintf(stderr, "invalid monitor index: %s (%s)\n", argv[i],
                                 listError.c_str());
                    return false;
                }
            }
        } else if (arg == "--no-cursor") {
            config->captureCursor = false;
        } else if (arg == "--audio") {
            config->audio = true;
        } else if (arg == "--dirty-regions") {
            config->dirtyRegions = true;
        } else if (arg == "--synthetic") {
            config->captureMonitors.clear();
            config->dir.clear();
        } else if (arg == "--dir" && hasValue) {
            config->captureMonitors.clear();
            config->dir = argv[++i];
        } else if (arg == "--scenario" && hasValue) {
            if (!qvdp::ParseSyntheticScenario(argv[++i], &config->scenario)) {
                std::fprintf(stderr, "unknown scenario: %s\n", argv[i]);
                return false;
            }
        } else if (arg == "--width" && hasValue) {
            // config の width/height は u16、タイル座標も u16 なので上限を切る
            if (!ParseInt(argv[++i], 1, qvdp::kMaxScreenSize, &number)) {
                std::fprintf(stderr, "invalid width: %s\n", argv[i]);
                return false;
            }
            config->width = static_cast<int>(number);
        } else if (arg == "--height" && hasValue) {
            if (!ParseInt(argv[++i], 1, qvdp::kMaxScreenSize, &number)) {
                std::fprintf(stderr, "invalid height: %s\n", argv[i]);
                return false;
            }
            config->height = static_cast<int>(number);
        } else if (arg == "--fps" && hasValue) {
            if (!ParseDouble(argv[++i], 0.1, qvdp::kMaxFps, &config->fps)) {
                std::fprintf(stderr, "invalid fps: %s\n", argv[i]);
                return false;
            }
            config->fpsSpecified = true;
        } else if (arg == "--port" && hasValue) {
            if (!ParseInt(argv[++i], 1, 65535, &number)) {
                std::fprintf(stderr, "invalid port: %s\n", argv[i]);
                return false;
            }
            config->port = static_cast<uint16_t>(number);
        } else if (arg == "--bind" && hasValue) {
            // 形式の検証は Server::Start の inet_pton に任せる
            config->bindAddress = argv[++i];
        } else if (arg == "--video" && hasValue) {
            const std::string mode = argv[++i];
            if (mode == "off") {
                config->video = qvdp::VideoMode::kOff;
            } else if (mode == "hevc") {
                config->video = qvdp::VideoMode::kHevc;
            } else {
                std::fprintf(stderr, "unknown video mode: %s\n", mode.c_str());
                return false;
            }
        } else if (arg == "--video-bitrate" && hasValue) {
            if (!ParseInt(argv[++i], qvdp::kMinVideoBitrateMbps, qvdp::kMaxVideoBitrateMbps,
                          &number)) {
                std::fprintf(stderr, "invalid video bitrate: %s\n", argv[i]);
                return false;
            }
            config->videoBitrateMbps = static_cast<int>(number);
        } else {
            std::fprintf(stderr, "unknown or incomplete option: %s\n", arg.c_str());
            return false;
        }
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    qvdp::ServerConfig config;
    bool listMonitors = false;
    bool ipcMode = false;
    bool showHelp = false;
    if (!ParseArgs(argc, argv, &config, &listMonitors, &ipcMode, &showHelp)) {
        return 2;
    }
    if (showHelp) {
        PrintUsage();
        return 0;
    }
    if (ipcMode) {
        return qvdp::ipc::RunIpcLoop();
    }

    if (listMonitors) {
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

    qvdp::ServerRunner runner;
    runner.SetLogCallback([](const std::string& line) {
        std::fputs(line.c_str(), stdout);
        std::fflush(stdout);
    });
    runner.SetErrorCallback([](const std::string& line) {
        std::fputs(line.c_str(), stderr);
        std::fflush(stderr);
    });

    std::string error;
    if (!runner.Start(config, &error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    // 従来どおり、致命的なエラーで止まるかプロセスが Ctrl+C で終了するまでブロックする
    return runner.Join();
}
