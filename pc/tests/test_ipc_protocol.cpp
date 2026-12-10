// Engine IPC（NDJSON コマンドパース・JSON レスポンス/イベント整形）の単体テスト
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

#include "ipc_protocol.h"

using namespace qvdp;
using namespace qvdp::ipc;

namespace {

void TestJsonStringEscaping() {
    assert(JsonString("hello") == "\"hello\"");
    assert(JsonString("\\\\.\\DISPLAY1") == "\"\\\\\\\\.\\\\DISPLAY1\"");
    assert(JsonString("a\"b\nc\td") == "\"a\\\"b\\nc\\td\"");
}

void TestParseCommands() {
    Command cmd;
    std::string err;

    // ping
    assert(ParseCommandLine("{\"id\":1,\"cmd\":\"ping\"}", &cmd, &err));
    assert(cmd.id == 1 && cmd.kind == CommandKind::kPing);

    // list_monitors + unknown extra key（前方互換）
    assert(ParseCommandLine("{\"id\":2,\"cmd\":\"list_monitors\",\"future\":{\"a\":[1,2]}}", &cmd,
                            &err));
    assert(cmd.id == 2 && cmd.kind == CommandKind::kListMonitors);

    // start（マルチモニタ＋各種パラメータ）
    assert(ParseCommandLine(
        "{\"id\":3,\"cmd\":\"start\",\"monitors\":[1,2],\"video\":\"hevc\",\"bitrate\":80,"
        "\"bind\":\"192.168.1.10\",\"port\":9631,\"cursor\":false,\"fps\":120}",
        &cmd, &err));
    assert(cmd.id == 3 && cmd.kind == CommandKind::kStart);
    assert(cmd.startConfig.captureMonitors.size() == 2);
    assert(cmd.startConfig.captureMonitors[0] == 1 && cmd.startConfig.captureMonitors[1] == 2);
    assert(cmd.startConfig.video == VideoMode::kHevc);
    assert(cmd.startConfig.videoBitrateMbps == 80);
    assert(cmd.startConfig.bindAddress == "192.168.1.10");
    assert(cmd.startConfig.port == 9631);
    assert(!cmd.startConfig.captureCursor);
    assert(cmd.startConfig.fpsSpecified && cmd.startConfig.fps == 120.0);

    // start（合成パターン＋可逆）
    assert(ParseCommandLine(
        "{\"id\":4,\"cmd\":\"start\",\"synthetic\":true,\"scenario\":\"burst\",\"video\":\"lossless\","
        "\"width\":1280,\"height\":800}",
        &cmd, &err));
    assert(cmd.kind == CommandKind::kStart);
    assert(cmd.startConfig.captureMonitors.empty());
    assert(cmd.startConfig.scenario == SyntheticScenario::kBurst);
    assert(cmd.startConfig.video == VideoMode::kOff);
    assert(cmd.startConfig.width == 1280 && cmd.startConfig.height == 800);

    // stop / get_stats / shutdown
    assert(ParseCommandLine("{\"id\":5,\"cmd\":\"stop\"}", &cmd, &err));
    assert(cmd.kind == CommandKind::kStop);
    assert(ParseCommandLine("{\"id\":6,\"cmd\":\"get_stats\"}", &cmd, &err));
    assert(cmd.kind == CommandKind::kGetStats);
    assert(ParseCommandLine("{\"id\":7,\"cmd\":\"shutdown\"}", &cmd, &err));
    assert(cmd.kind == CommandKind::kShutdown);

    // エラー系（アルファベット順で id より前に不正キーがあっても id が回収されること）
    assert(!ParseCommandLine("not json", &cmd, &err));
    assert(!ParseCommandLine("{\"id\":8,\"cmd\":\"unknown_cmd\"}", &cmd, &err));
    assert(cmd.id == 8);
    assert(!ParseCommandLine("{\"bitrate\":9999,\"cmd\":\"start\",\"id\":10}", &cmd, &err));
    assert(cmd.id == 10);
    assert(!ParseCommandLine("{\"id\":9,\"cmd\":\"start\",\"monitors\":[0,1,2,3]}", &cmd, &err));
    assert(!ParseCommandLine("{\"id\":11,\"cmd\":\"start\",\"port\":0}", &cmd, &err));
    assert(!ParseCommandLine("{\"id\":12,\"cmd\":\"start\",\"monitors\":[]}", &cmd, &err));
    // \uXXXX エスケープを含む未知キーも安全にスキップできる
    assert(ParseCommandLine("{\"id\":13,\"cmd\":\"ping\",\"note\":\"a\\u0041b\"}", &cmd, &err));
    assert(cmd.id == 13 && cmd.kind == CommandKind::kPing);
}

void TestFormatResponsesAndEvents() {
    assert(FormatOkResponse(1) == "{\"id\":1,\"ok\":true}");
    assert(FormatErrorResponse(2, "bad \"arg\"") ==
           "{\"id\":2,\"ok\":false,\"error\":\"bad \\\"arg\\\"\"}");
    assert(FormatReadyEvent("windows", "MY-PC") ==
           "{\"event\":\"ready\",\"os\":\"windows\",\"host\":\"MY-PC\"}");
    assert(FormatLogEvent("info", "hello world\r\n") ==
           "{\"event\":\"log\",\"level\":\"info\",\"line\":\"hello world\"}");

    // NaN / Inf が不正な JSON にならないこと
    ServerRunnerStats nanStats;
    nanStats.sentFps = std::numeric_limits<double>::quiet_NaN();
    nanStats.rttMs = std::numeric_limits<double>::infinity();
    const std::string statsJson = FormatStatsData(nanStats);
    assert(statsJson.find("nan") == std::string::npos);
    assert(statsJson.find("inf") == std::string::npos);

    std::vector<MonitorInfo> monitors;
    MonitorInfo m;
    m.deviceName = "\\\\.\\DISPLAY1";
    m.key = "mon-key-1";
    m.width = 2560;
    m.height = 1440;
    m.primary = true;
    monitors.push_back(m);
    const std::string monJson = FormatMonitorsData(monitors);
    assert(monJson.find("\"width\":2560") != std::string::npos);
    assert(monJson.find("\"primary\":true") != std::string::npos);
    assert(monJson.find("\\\\\\\\.\\\\DISPLAY1") != std::string::npos);
}

}  // namespace

int main() {
    TestJsonStringEscaping();
    TestParseCommands();
    TestFormatResponsesAndEvents();
    std::printf("test_ipc_protocol: ok\n");
    return 0;
}
