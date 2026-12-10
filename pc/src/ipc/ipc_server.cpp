#include "ipc_server.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "frame_source.h"
#include "ipc_protocol.h"
#include "platform/os_util.h"
#include "server_runner.h"

namespace qvdp::ipc {
namespace {

std::string CurrentOsName() {
    switch (LocalOsKind()) {
        case kOsKindWindows:
            return "windows";
        case kOsKindMacOS:
            return "macos";
        default:
            return "unknown";
    }
}

class StdoutEmitter {
public:
    void Emit(const std::string& jsonLine) {
        std::lock_guard<std::mutex> lock(mutex_);
        std::fwrite(jsonLine.data(), 1, jsonLine.size(), stdout);
        std::fputc('\n', stdout);
        std::fflush(stdout);
    }

private:
    std::mutex mutex_;
};

}  // namespace

int RunIpcLoop() {
    StdoutEmitter emitter;
    const std::string osName = CurrentOsName();
    const std::string hostName = LocalComputerName();

    ServerRunner runner;
    runner.SetLogCallback([&](const std::string& line) {
        emitter.Emit(FormatLogEvent("info", line));
    });
    runner.SetErrorCallback([&](const std::string& line) {
        emitter.Emit(FormatLogEvent("error", line));
    });

    // 500ms ごとに統計と状態変化をプッシュする監視スレッド（終了時は即座に起床）
    std::mutex exitMutex;
    std::condition_variable exitCv;
    bool exiting = false;

    auto stopStatsThread = [&](std::thread& t) {
        {
            std::lock_guard<std::mutex> lock(exitMutex);
            exiting = true;
        }
        exitCv.notify_all();
        if (t.joinable()) {
            t.join();
        }
    };

    std::thread statsThread([&] {
        bool lastRunning = false;
        bool lastConnected = false;
        bool lastFailed = false;
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(exitMutex);
                if (exitCv.wait_for(lock, std::chrono::milliseconds(500), [&] { return exiting; })) {
                    break;
                }
            }
            const ServerRunnerStats stats = runner.GetStats();
            if (stats.running != lastRunning || stats.connected != lastConnected ||
                stats.sourceFailed != lastFailed) {
                lastRunning = stats.running;
                lastConnected = stats.connected;
                lastFailed = stats.sourceFailed;
                emitter.Emit(FormatStateEvent(stats.running, stats.connected, stats.sourceFailed));
            }
            if (stats.running) {
                emitter.Emit(FormatStatsEvent(stats));
            }
        }
    });

    emitter.Emit(FormatReadyEvent(osName, hostName));

    std::string line;
    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty()) {
            continue;
        }

        Command cmd;
        std::string parseError;
        if (!ParseCommandLine(line, &cmd, &parseError)) {
            emitter.Emit(FormatErrorResponse(cmd.id, parseError));
            continue;
        }

        switch (cmd.kind) {
            case CommandKind::kPing: {
                emitter.Emit(FormatOkResponse(cmd.id, FormatHostInfoData(osName, hostName)));
                break;
            }
            case CommandKind::kListMonitors: {
                std::vector<MonitorInfo> monitors;
                std::string error;
                if (!ListMonitors(&monitors, &error)) {
                    emitter.Emit(FormatErrorResponse(cmd.id, error));
                } else {
                    emitter.Emit(FormatOkResponse(cmd.id, FormatMonitorsData(monitors)));
                }
                break;
            }
            case CommandKind::kStart: {
                // sourceFailed 等で thread_ が joinable なまま running_==false になっていても確実に畳む
                runner.Stop();
                std::string error;
                if (!runner.Start(cmd.startConfig, &error)) {
                    emitter.Emit(FormatErrorResponse(cmd.id, error));
                } else {
                    emitter.Emit(FormatOkResponse(cmd.id));
                    const ServerRunnerStats st = runner.GetStats();
                    emitter.Emit(FormatStateEvent(st.running, st.connected, st.sourceFailed));
                }
                break;
            }
            case CommandKind::kStop: {
                runner.Stop();
                emitter.Emit(FormatOkResponse(cmd.id));
                emitter.Emit(FormatStateEvent(false, false, false));
                break;
            }
            case CommandKind::kGetStats: {
                emitter.Emit(FormatOkResponse(cmd.id, FormatStatsData(runner.GetStats())));
                break;
            }
            case CommandKind::kShutdown: {
                runner.Stop();
                emitter.Emit(FormatOkResponse(cmd.id));
                stopStatsThread(statsThread);
                return 0;
            }
            case CommandKind::kInvalid: {
                emitter.Emit(FormatErrorResponse(cmd.id, "invalid command"));
                break;
            }
        }
    }

    runner.Stop();
    stopStatsThread(statsThread);
    return 0;
}

}  // namespace qvdp::ipc
