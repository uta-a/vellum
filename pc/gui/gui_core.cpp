#include "gui_core.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <sstream>
#include <system_error>

namespace vellum::gui {

namespace {

std::string Trim(const std::string& text) {
    size_t begin = 0;
    size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin]))) {
        ++begin;
    }
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) {
        --end;
    }
    return text.substr(begin, end - begin);
}

std::vector<std::string> SplitLines(const std::string& text) {
    std::vector<std::string> lines;
    std::istringstream stream(text);
    std::string line;
    while (std::getline(stream, line)) {
        // CRLF 対応（getline は \n までしか取らない）
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        lines.push_back(line);
    }
    return lines;
}

std::vector<std::string> SplitWhitespace(const std::string& text) {
    std::vector<std::string> tokens;
    std::istringstream stream(text);
    std::string token;
    while (stream >> token) {
        tokens.push_back(token);
    }
    return tokens;
}

bool ParseBool(const std::string& value, bool defaultValue) {
    const std::string v = Trim(value);
    if (v == "1" || v == "true" || v == "yes") {
        return true;
    }
    if (v == "0" || v == "false" || v == "no") {
        return false;
    }
    return defaultValue;
}

std::string ToLower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

}  // namespace

Settings ParseSettingsIni(const std::string& iniText) {
    Settings settings;
    for (const std::string& rawLine : SplitLines(iniText)) {
        const std::string line = Trim(rawLine);
        if (line.empty() || line[0] == '#' || line[0] == ';') {
            continue;
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        const std::string key = Trim(line.substr(0, eq));
        const std::string value = Trim(line.substr(eq + 1));
        if (key == "monitor") {
            settings.monitorDeviceName = value;
        } else if (key == "video_mode") {
            settings.videoMode = ParseBool(value, settings.videoMode);
        } else if (key == "video_bitrate_mbps") {
            try {
                settings.videoBitrateMbps = std::stoi(value);
            } catch (const std::exception&) {
                // 壊れた値は既定値のまま無視する
            }
        } else if (key == "adb_path") {
            settings.adbPath = value;
        } else if (key == "connection_mode") {
            if (value == "usb") {
                settings.connectionMode = ConnectionMode::kUsb;
            } else if (value == "wifi") {
                settings.connectionMode = ConnectionMode::kWifi;
            }
        } else if (key == "wifi_bind_address") {
            // bind と adb の引数（setprop）に使うので、プライベート範囲の IPv4 以外は捨てる
            if (IsPrivateIPv4Address(value)) {
                settings.wifiBindAddress = value;
            }
        }
        // 未知のキーは無視する（将来の設定項目追加でも古い vellum.exe が落ちないように）
    }
    return settings;
}

std::string SerializeSettingsIni(const Settings& settings) {
    std::string text;
    text += "# vellum settings (auto-generated)\n";
    text += "monitor=" + settings.monitorDeviceName + "\n";
    text += std::string("video_mode=") + (settings.videoMode ? "1" : "0") + "\n";
    text += "video_bitrate_mbps=" + std::to_string(settings.videoBitrateMbps) + "\n";
    text += "adb_path=" + settings.adbPath + "\n";
    text += std::string("connection_mode=") +
            (settings.connectionMode == ConnectionMode::kWifi ? "wifi" : "usb") + "\n";
    text += "wifi_bind_address=" + settings.wifiBindAddress + "\n";
    return text;
}

std::vector<std::string> ParseAdbDevices(const std::string& output) {
    std::vector<std::string> serials;
    for (const std::string& rawLine : SplitLines(output)) {
        const std::string line = Trim(rawLine);
        if (line.empty() || line == "List of devices attached") {
            continue;
        }
        const std::vector<std::string> tokens = SplitWhitespace(line);
        if (tokens.size() < 2) {
            continue;
        }
        // unauthorized・offline・no permissions 等は選ばない
        if (tokens[1] == "device") {
            serials.push_back(tokens[0]);
        }
    }
    return serials;
}

std::string ParseGetPropModel(const std::string& output) { return Trim(output); }

QuestSelectionResult SelectQuestDevice(const std::vector<std::string>& serials,
                                       const std::vector<std::string>& models) {
    const size_t count = std::min(serials.size(), models.size());
    QuestSelectionResult result;
    for (size_t i = 0; i < count; ++i) {
        if (models[i].find("Quest") != std::string::npos) {
            if (result.status == QuestSelectionStatus::kFound) {
                result.status = QuestSelectionStatus::kMultipleFound;
                result.serial.clear();
                return result;
            }
            result.status = QuestSelectionStatus::kFound;
            result.serial = serials[i];
        }
    }
    return result;
}

bool ParseIPv4Address(const std::string& text, uint8_t out[4]) {
    uint8_t octets[4] = {};
    size_t pos = 0;
    for (int i = 0; i < 4; ++i) {
        if (i > 0) {
            if (pos >= text.size() || text[pos] != '.') {
                return false;
            }
            ++pos;
        }
        const size_t begin = pos;
        int value = 0;
        while (pos < text.size() && pos - begin < 3 && text[pos] >= '0' && text[pos] <= '9') {
            value = value * 10 + (text[pos] - '0');
            ++pos;
        }
        const size_t digits = pos - begin;
        const bool moreDigits = pos < text.size() && text[pos] >= '0' && text[pos] <= '9';
        // 桁なし・4 桁以上・255 超・先頭 0（"01" は 8 進と紛らわしい）は受け付けない
        if (digits == 0 || moreDigits || value > 255 || (digits > 1 && text[begin] == '0')) {
            return false;
        }
        octets[i] = static_cast<uint8_t>(value);
    }
    if (pos != text.size()) {
        return false;
    }
    if (out != nullptr) {
        std::copy(octets, octets + 4, out);
    }
    return true;
}

bool IsPrivateIPv4Address(const std::string& text) {
    uint8_t o[4] = {};
    if (!ParseIPv4Address(text, o)) {
        return false;
    }
    return o[0] == 10 || (o[0] == 172 && o[1] >= 16 && o[1] <= 31) || (o[0] == 192 && o[1] == 168);
}

std::vector<LanAddress> FilterPrivateLanAddresses(const std::vector<LanAddress>& addresses) {
    std::vector<LanAddress> result;
    for (const LanAddress& candidate : addresses) {
        if (IsPrivateIPv4Address(candidate.address) && FindLanAddress(result, candidate.address) < 0) {
            result.push_back(candidate);
        }
    }
    return result;
}

std::string FormatLanAddressLabel(const LanAddress& address) {
    if (address.adapterName.empty()) {
        return address.address;
    }
    return address.address + "（" + address.adapterName + "）";
}

int FindLanAddress(const std::vector<LanAddress>& addresses, const std::string& address) {
    for (size_t i = 0; i < addresses.size(); ++i) {
        if (addresses[i].address == address) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

int SelectLanAddressIndex(const std::vector<LanAddress>& addresses, const std::string& savedAddress) {
    if (addresses.empty()) {
        return -1;
    }
    const int found = savedAddress.empty() ? -1 : FindLanAddress(addresses, savedAddress);
    return found >= 0 ? found : 0;
}

bool IsExecutableFile(const std::string& path) {
    if (path.empty()) {
        return false;
    }
    std::error_code ec;
    const std::filesystem::path p(path);
    const std::filesystem::file_status st = std::filesystem::status(p, ec);
    if (ec || !std::filesystem::is_regular_file(st)) {
        return false;
    }
#ifdef _WIN32
    return ToLower(p.extension().string()) == ".exe";
#else
    const auto perms = st.permissions();
    return (perms & (std::filesystem::perms::owner_exec | std::filesystem::perms::group_exec |
                     std::filesystem::perms::others_exec)) != std::filesystem::perms::none;
#endif
}

namespace {

std::vector<std::string> WithSerial(const std::string& serial, std::vector<std::string> args) {
    if (!serial.empty()) {
        std::vector<std::string> withSerial = {"-s", serial};
        withSerial.insert(withSerial.end(), args.begin(), args.end());
        return withSerial;
    }
    return args;
}

std::string PortSpec() { return "tcp:" + std::to_string(kQuestPort); }

}  // namespace

std::vector<std::string> BuildAdbReverseAddArgs(const std::string& serial) {
    return WithSerial(serial, {"reverse", PortSpec(), PortSpec()});
}

std::vector<std::string> BuildAdbReverseRemoveArgs(const std::string& serial) {
    // --remove-all は使わない。tcp:9631 以外の reverse（他の実験用ポート等）を残すため
    return WithSerial(serial, {"reverse", "--remove", PortSpec()});
}

std::vector<std::string> BuildAdbStartActivityArgs(const std::string& serial) {
    return WithSerial(serial, {"shell", "am", "start", "-n", kQuestActivity});
}

std::vector<std::string> BuildAdbSetHostArgs(const std::string& serial,
                                             const std::string& hostValue) {
    if (hostValue.empty()) {
        // 空文字を setprop の引数として渡すには、リモート側のシェルに空文字列リテラルとして
        // 解釈させる必要がある（docs/usage.md の `setprop debug.vellum.host ''`）。
        // adb shell の 1 引数としてそのままリモートのコマンド文字列にする
        const std::string remoteCommand = std::string("setprop ") + kHostProperty + " ''";
        return WithSerial(serial, {"shell", remoteCommand});
    }
    return WithSerial(serial, {"shell", "setprop", kHostProperty, hostValue});
}

std::vector<std::string> BuildAdbSetPortArgs(const std::string& serial, uint16_t port) {
    return WithSerial(serial, {"shell", "setprop", kPortProperty, std::to_string(port)});
}

std::vector<std::string> BuildAdbDevicesArgs() { return {"devices"}; }

std::vector<std::string> BuildAdbGetPropModelArgs(const std::string& serial) {
    return WithSerial(serial, {"shell", "getprop", "ro.product.model"});
}

}  // namespace vellum::gui
