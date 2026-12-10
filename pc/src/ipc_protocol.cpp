#include "ipc_protocol.h"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <sstream>

#include "multi_screen.h"

namespace qvdp::ipc {
namespace {

void SkipWs(const std::string& s, size_t* pos) {
    while (*pos < s.size() && std::isspace(static_cast<unsigned char>(s[*pos]))) {
        ++(*pos);
    }
}

bool ParseJsonString(const std::string& s, size_t* pos, std::string* out) {
    SkipWs(s, pos);
    if (*pos >= s.size() || s[*pos] != '"') {
        return false;
    }
    ++(*pos);
    out->clear();
    while (*pos < s.size()) {
        const char c = s[(*pos)++];
        if (c == '"') {
            return true;
        }
        if (c == '\\') {
            if (*pos >= s.size()) {
                return false;
            }
            const char esc = s[(*pos)++];
            switch (esc) {
                case '"':  out->push_back('"'); break;
                case '\\': out->push_back('\\'); break;
                case '/':  out->push_back('/'); break;
                case 'b':  out->push_back('\b'); break;
                case 'f':  out->push_back('\f'); break;
                case 'n':  out->push_back('\n'); break;
                case 'r':  out->push_back('\r'); break;
                case 't':  out->push_back('\t'); break;
                case 'u': {
                    if (*pos + 4 > s.size()) {
                        return false;
                    }
                    uint32_t cp = 0;
                    for (int i = 0; i < 4; ++i) {
                        const char h = s[(*pos)++];
                        cp <<= 4;
                        if (h >= '0' && h <= '9') {
                            cp |= static_cast<uint32_t>(h - '0');
                        } else if (h >= 'a' && h <= 'f') {
                            cp |= static_cast<uint32_t>(10 + h - 'a');
                        } else if (h >= 'A' && h <= 'F') {
                            cp |= static_cast<uint32_t>(10 + h - 'A');
                        } else {
                            return false;
                        }
                    }
                    if (cp < 0x80) {
                        out->push_back(static_cast<char>(cp));
                    } else if (cp < 0x800) {
                        out->push_back(static_cast<char>(0xc0 | (cp >> 6)));
                        out->push_back(static_cast<char>(0x80 | (cp & 0x3f)));
                    } else {
                        out->push_back(static_cast<char>(0xe0 | (cp >> 12)));
                        out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
                        out->push_back(static_cast<char>(0x80 | (cp & 0x3f)));
                    }
                    break;
                }
                default:
                    return false;
            }
        } else if (static_cast<unsigned char>(c) < 0x20) {
            return false;
        } else {
            out->push_back(c);
        }
    }
    return false;
}

bool ParseJsonInt64(const std::string& s, size_t* pos, int64_t* out) {
    SkipWs(s, pos);
    if (*pos >= s.size()) {
        return false;
    }
    const char* start = s.c_str() + *pos;
    char* end = nullptr;
    const long long v = std::strtoll(start, &end, 10);
    if (end == start) {
        return false;
    }
    *pos = static_cast<size_t>(end - s.c_str());
    *out = static_cast<int64_t>(v);
    return true;
}

bool ParseJsonDouble(const std::string& s, size_t* pos, double* out) {
    SkipWs(s, pos);
    if (*pos >= s.size()) {
        return false;
    }
    const char* start = s.c_str() + *pos;
    char* end = nullptr;
    const double v = std::strtod(start, &end);
    if (end == start) {
        return false;
    }
    *pos = static_cast<size_t>(end - s.c_str());
    *out = v;
    return true;
}

bool ParseJsonBool(const std::string& s, size_t* pos, bool* out) {
    SkipWs(s, pos);
    if (s.compare(*pos, 4, "true") == 0) {
        *pos += 4;
        *out = true;
        return true;
    }
    if (s.compare(*pos, 5, "false") == 0) {
        *pos += 5;
        *out = false;
        return true;
    }
    return false;
}

bool ParseJsonIntArray(const std::string& s, size_t* pos, std::vector<int>* out) {
    SkipWs(s, pos);
    if (*pos >= s.size() || s[*pos] != '[') {
        return false;
    }
    ++(*pos);
    out->clear();
    SkipWs(s, pos);
    if (*pos < s.size() && s[*pos] == ']') {
        ++(*pos);
        return true;
    }
    for (;;) {
        int64_t val = 0;
        if (!ParseJsonInt64(s, pos, &val) || val < 0 || val > 255) {
            return false;
        }
        out->push_back(static_cast<int>(val));
        SkipWs(s, pos);
        if (*pos >= s.size()) {
            return false;
        }
        if (s[*pos] == ']') {
            ++(*pos);
            return true;
        }
        if (s[*pos] != ',') {
            return false;
        }
        ++(*pos);
    }
}

bool SkipJsonValue(const std::string& s, size_t* pos);

bool SkipJsonComposite(const std::string& s, size_t* pos, char openCh, char closeCh) {
    if (*pos >= s.size() || s[*pos] != openCh) {
        return false;
    }
    ++(*pos);
    int depth = 1;
    bool inStr = false;
    while (*pos < s.size() && depth > 0) {
        const char c = s[(*pos)++];
        if (inStr) {
            if (c == '\\') {
                if (*pos < s.size()) {
                    ++(*pos);
                }
            } else if (c == '"') {
                inStr = false;
            }
        } else {
            if (c == '"') {
                inStr = true;
            } else if (c == openCh) {
                ++depth;
            } else if (c == closeCh) {
                --depth;
            }
        }
    }
    return depth == 0 && !inStr;
}

bool SkipJsonValue(const std::string& s, size_t* pos) {
    SkipWs(s, pos);
    if (*pos >= s.size()) {
        return false;
    }
    const char c = s[*pos];
    if (c == '"') {
        std::string dummy;
        return ParseJsonString(s, pos, &dummy);
    }
    if (c == '{') {
        return SkipJsonComposite(s, pos, '{', '}');
    }
    if (c == '[') {
        return SkipJsonComposite(s, pos, '[', ']');
    }
    if (s.compare(*pos, 4, "true") == 0) {
        *pos += 4;
        return true;
    }
    if (s.compare(*pos, 5, "false") == 0) {
        *pos += 5;
        return true;
    }
    if (s.compare(*pos, 4, "null") == 0) {
        *pos += 4;
        return true;
    }
    double dummy = 0.0;
    return ParseJsonDouble(s, pos, &dummy);
}

std::string FormatDouble(double v) {
    if (!std::isfinite(v)) {
        return "-1.00";
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.2f", v);
    return buf;
}

// 検証エラー時でも呼び出し元のリクエスト id を返せるよう、行内の "id": <int> をフォールバック抽出する
int64_t TryExtractRequestId(const std::string& line) {
    const size_t keyPos = line.find("\"id\"");
    if (keyPos == std::string::npos) {
        return 0;
    }
    size_t pos = keyPos + 4;
    SkipWs(line, &pos);
    if (pos >= line.size() || line[pos] != ':') {
        return 0;
    }
    ++pos;
    int64_t id = 0;
    return ParseJsonInt64(line, &pos, &id) ? id : 0;
}

}  // namespace

std::string JsonString(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char hex[8];
                    std::snprintf(hex, sizeof(hex), "\\u%04x", static_cast<unsigned>(c));
                    out += hex;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
    return out;
}

bool ParseCommandLine(const std::string& line, Command* out, std::string* error) {
    if (out == nullptr || error == nullptr) {
        return false;
    }
    *out = Command();
    error->clear();
    // 途中キーで検証失敗しても呼び出し元が応答を対応付けられるよう、先に id を拾っておく
    out->id = TryExtractRequestId(line);

    size_t pos = 0;
    SkipWs(line, &pos);
    if (pos >= line.size() || line[pos] != '{') {
        *error = "expected JSON object";
        return false;
    }
    ++pos;

    std::string cmdName;
    bool synthetic = false;
    bool hasMonitors = false;

    SkipWs(line, &pos);
    if (pos < line.size() && line[pos] == '}') {
        *error = "missing cmd";
        return false;
    }

    for (;;) {
        std::string key;
        if (!ParseJsonString(line, &pos, &key)) {
            *error = "invalid key";
            return false;
        }
        SkipWs(line, &pos);
        if (pos >= line.size() || line[pos] != ':') {
            *error = "expected ':' after key";
            return false;
        }
        ++pos;

        if (key == "id") {
            if (!ParseJsonInt64(line, &pos, &out->id)) {
                *error = "invalid id";
                return false;
            }
        } else if (key == "cmd") {
            if (!ParseJsonString(line, &pos, &cmdName)) {
                *error = "invalid cmd";
                return false;
            }
        } else if (key == "monitors") {
            if (!ParseJsonIntArray(line, &pos, &out->startConfig.captureMonitors)) {
                *error = "invalid monitors";
                return false;
            }
            if (out->startConfig.captureMonitors.size() > kMaxScreens) {
                *error = "too many monitors (max 3)";
                return false;
            }
            hasMonitors = true;
        } else if (key == "video") {
            std::string mode;
            if (!ParseJsonString(line, &pos, &mode)) {
                *error = "invalid video mode";
                return false;
            }
            if (mode == "hevc") {
                out->startConfig.video = VideoMode::kHevc;
            } else if (mode == "off" || mode == "lossless") {
                out->startConfig.video = VideoMode::kOff;
            } else {
                *error = "unknown video mode: " + mode;
                return false;
            }
        } else if (key == "bitrate") {
            int64_t mbps = 0;
            if (!ParseJsonInt64(line, &pos, &mbps) || mbps < kMinVideoBitrateMbps ||
                mbps > kMaxVideoBitrateMbps) {
                *error = "invalid bitrate";
                return false;
            }
            out->startConfig.videoBitrateMbps = static_cast<int>(mbps);
        } else if (key == "bind") {
            if (!ParseJsonString(line, &pos, &out->startConfig.bindAddress)) {
                *error = "invalid bind address";
                return false;
            }
        } else if (key == "port") {
            int64_t port = 0;
            if (!ParseJsonInt64(line, &pos, &port) || port < 1 || port > 65535) {
                *error = "invalid port";
                return false;
            }
            out->startConfig.port = static_cast<uint16_t>(port);
        } else if (key == "cursor") {
            if (!ParseJsonBool(line, &pos, &out->startConfig.captureCursor)) {
                *error = "invalid cursor";
                return false;
            }
        } else if (key == "audio") {
            if (!ParseJsonBool(line, &pos, &out->startConfig.audio)) {
                *error = "invalid audio";
                return false;
            }
        } else if (key == "fps") {
            double fps = 0.0;
            if (!ParseJsonDouble(line, &pos, &fps) || fps < 0.1 || fps > kMaxFps) {
                *error = "invalid fps";
                return false;
            }
            out->startConfig.fps = fps;
            out->startConfig.fpsSpecified = true;
        } else if (key == "synthetic") {
            if (!ParseJsonBool(line, &pos, &synthetic)) {
                *error = "invalid synthetic";
                return false;
            }
        } else if (key == "scenario") {
            std::string name;
            if (!ParseJsonString(line, &pos, &name) ||
                !ParseSyntheticScenario(name, &out->startConfig.scenario)) {
                *error = "invalid scenario";
                return false;
            }
        } else if (key == "width") {
            int64_t w = 0;
            if (!ParseJsonInt64(line, &pos, &w) || w < 1 || w > kMaxScreenSize) {
                *error = "invalid width";
                return false;
            }
            out->startConfig.width = static_cast<int>(w);
        } else if (key == "height") {
            int64_t h = 0;
            if (!ParseJsonInt64(line, &pos, &h) || h < 1 || h > kMaxScreenSize) {
                *error = "invalid height";
                return false;
            }
            out->startConfig.height = static_cast<int>(h);
        } else {
            // 前方互換のため未知のキーは無視して読み飛ばす
            if (!SkipJsonValue(line, &pos)) {
                *error = "invalid value for key: " + key;
                return false;
            }
        }

        SkipWs(line, &pos);
        if (pos >= line.size()) {
            *error = "unterminated JSON object";
            return false;
        }
        if (line[pos] == '}') {
            ++pos;
            break;
        }
        if (line[pos] != ',') {
            *error = "expected ',' or '}'";
            return false;
        }
        ++pos;
    }

    if (cmdName == "ping") {
        out->kind = CommandKind::kPing;
    } else if (cmdName == "list_monitors") {
        out->kind = CommandKind::kListMonitors;
    } else if (cmdName == "start") {
        out->kind = CommandKind::kStart;
        if (synthetic) {
            out->startConfig.captureMonitors.clear();
        } else if (!hasMonitors) {
            out->startConfig.captureMonitors = {0};
        } else if (out->startConfig.captureMonitors.empty()) {
            *error = "monitors must not be empty unless synthetic is true";
            return false;
        }
    } else if (cmdName == "stop") {
        out->kind = CommandKind::kStop;
    } else if (cmdName == "get_stats") {
        out->kind = CommandKind::kGetStats;
    } else if (cmdName == "shutdown") {
        out->kind = CommandKind::kShutdown;
    } else {
        *error = "unknown cmd: " + cmdName;
        return false;
    }

    return true;
}

std::string FormatOkResponse(int64_t id, const std::string& dataJson) {
    std::ostringstream os;
    os << "{\"id\":" << id << ",\"ok\":true";
    if (!dataJson.empty()) {
        os << ",\"data\":" << dataJson;
    }
    os << "}";
    return os.str();
}

std::string FormatErrorResponse(int64_t id, const std::string& message) {
    std::ostringstream os;
    os << "{\"id\":" << id << ",\"ok\":false,\"error\":" << JsonString(message) << "}";
    return os.str();
}

std::string FormatHostInfoData(const std::string& osName, const std::string& hostName) {
    std::ostringstream os;
    os << "{\"os\":" << JsonString(osName) << ",\"host\":" << JsonString(hostName) << "}";
    return os.str();
}

std::string FormatMonitorsData(const std::vector<MonitorInfo>& monitors) {
    std::ostringstream os;
    os << "{\"monitors\":[";
    for (size_t i = 0; i < monitors.size(); ++i) {
        const MonitorInfo& m = monitors[i];
        if (i > 0) {
            os << ",";
        }
        os << "{\"index\":" << i
           << ",\"deviceName\":" << JsonString(m.deviceName)
           << ",\"key\":" << JsonString(m.key)
           << ",\"width\":" << m.width
           << ",\"height\":" << m.height
           << ",\"primary\":" << (m.primary ? "true" : "false")
           << "}";
    }
    os << "]}";
    return os.str();
}

std::string FormatStatsData(const ServerRunnerStats& stats) {
    std::ostringstream os;
    os << "{\"running\":" << (stats.running ? "true" : "false")
       << ",\"connected\":" << (stats.connected ? "true" : "false")
       << ",\"sourceFailed\":" << (stats.sourceFailed ? "true" : "false")
       << ",\"mode\":" << JsonString(stats.mode)
       << ",\"fps\":" << FormatDouble(stats.sentFps)
       << ",\"kibps\":" << FormatDouble(stats.sentKiBps)
       << ",\"rttMs\":" << FormatDouble(stats.rttMs)
       << ",\"totalLatencyMs\":" << FormatDouble(stats.totalLatencyMs)
       << ",\"encodeLatencyMs\":" << FormatDouble(stats.encodeLatencyMs)
       << ",\"idle\":" << (stats.idle ? "true" : "false")
       << "}";
    return os.str();
}

std::string FormatReadyEvent(const std::string& osName, const std::string& hostName) {
    std::ostringstream os;
    os << "{\"event\":\"ready\",\"os\":" << JsonString(osName)
       << ",\"host\":" << JsonString(hostName) << "}";
    return os.str();
}

std::string FormatStateEvent(bool running, bool connected, bool sourceFailed) {
    std::ostringstream os;
    os << "{\"event\":\"state\",\"running\":" << (running ? "true" : "false")
       << ",\"connected\":" << (connected ? "true" : "false")
       << ",\"sourceFailed\":" << (sourceFailed ? "true" : "false")
       << "}";
    return os.str();
}

std::string FormatStatsEvent(const ServerRunnerStats& stats) {
    std::ostringstream os;
    os << "{\"event\":\"stats\",\"data\":" << FormatStatsData(stats) << "}";
    return os.str();
}

std::string FormatLogEvent(const std::string& level, const std::string& line) {
    std::string trimmed = line;
    while (!trimmed.empty() && (trimmed.back() == '\n' || trimmed.back() == '\r')) {
        trimmed.pop_back();
    }
    std::ostringstream os;
    os << "{\"event\":\"log\",\"level\":" << JsonString(level)
       << ",\"line\":" << JsonString(trimmed) << "}";
    return os.str();
}

}  // namespace qvdp::ipc
