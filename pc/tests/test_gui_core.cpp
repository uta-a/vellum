// vellum（GUI）の OS 非依存ロジック（設定ファイルの読み書き、adb 出力の解析、Quest 選択、
// adb の固定引数の組み立て、Wi-Fi の待ち受けアドレスの判定）を確認する
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <fstream>
#include <filesystem>

#include "gui_core.h"

using namespace vellum::gui;

namespace {

void TestSettingsRoundTrip() {
    Settings settings;
    settings.monitorDeviceName = "\\\\.\\DISPLAY2";
    settings.videoMode = false;
    settings.videoBitrateMbps = 80;
    settings.adbPath = "C:\\ADB\\adb.exe";

    const std::string ini = SerializeSettingsIni(settings);
    const Settings parsed = ParseSettingsIni(ini);
    assert(parsed.monitorDeviceName == settings.monitorDeviceName);
    assert(parsed.videoMode == settings.videoMode);
    assert(parsed.videoBitrateMbps == settings.videoBitrateMbps);
    assert(parsed.adbPath == settings.adbPath);
}

void TestSettingsDefaultsOnMalformedInput() {
    // 壊れた内容・未知のキーでも既定値のまま、例外を投げずに読める
    const Settings parsed = ParseSettingsIni(
        "not a valid line\n"
        "# comment\n"
        "\n"
        "video_bitrate_mbps=not_a_number\n"
        "unknown_key=1\n"
        "video_mode=yes\n");
    assert(parsed.monitorDeviceName.empty());
    assert(parsed.videoMode == true);
    assert(parsed.videoBitrateMbps == 50);  // 既定値のまま
    assert(parsed.adbPath.empty());
}

void TestParseAdbDevices() {
    const std::string output =
        "List of devices attached\n"
        "1A2B3C4D\tdevice\n"
        "5E6F7A8B\tunauthorized\n"
        "9C0D1E2F\tdevice\n"
        "\n";
    const std::vector<std::string> serials = ParseAdbDevices(output);
    assert(serials.size() == 2);
    assert(serials[0] == "1A2B3C4D");
    assert(serials[1] == "9C0D1E2F");
}

void TestParseAdbDevicesEmpty() {
    assert(ParseAdbDevices("List of devices attached\n\n").empty());
    assert(ParseAdbDevices("").empty());
}

void TestParseGetPropModel() {
    assert(ParseGetPropModel("Quest 3S\n") == "Quest 3S");
    assert(ParseGetPropModel("  Pixel 8  \r\n") == "Pixel 8");
    assert(ParseGetPropModel("\n") == "");
}

void TestSelectQuestDeviceFound() {
    const std::vector<std::string> serials = {"AAA", "BBB"};
    const std::vector<std::string> models = {"Pixel 8", "Quest 3S"};
    const QuestSelectionResult result = SelectQuestDevice(serials, models);
    assert(result.status == QuestSelectionStatus::kFound);
    assert(result.serial == "BBB");
}

void TestSelectQuestDeviceNone() {
    const std::vector<std::string> serials = {"AAA", "BBB"};
    const std::vector<std::string> models = {"Pixel 8", "SM-G991"};
    const QuestSelectionResult result = SelectQuestDevice(serials, models);
    assert(result.status == QuestSelectionStatus::kNoneFound);
}

void TestSelectQuestDeviceMultiple() {
    const std::vector<std::string> serials = {"AAA", "BBB", "CCC"};
    const std::vector<std::string> models = {"Quest 2", "Pixel 8", "Quest 3S"};
    const QuestSelectionResult result = SelectQuestDevice(serials, models);
    assert(result.status == QuestSelectionStatus::kMultipleFound);
    assert(result.serial.empty());
}

void TestSelectQuestDeviceEmpty() {
    const QuestSelectionResult result = SelectQuestDevice({}, {});
    assert(result.status == QuestSelectionStatus::kNoneFound);
}

void TestIsExecutableFile() {
    const std::filesystem::path dir = std::filesystem::temp_directory_path();
    const std::filesystem::path exePath = dir / "vellum_test_gui_core_fake_adb.exe";
    const std::filesystem::path txtPath = dir / "vellum_test_gui_core_fake_adb.txt";
    {
        std::ofstream exeFile(exePath, std::ios::binary);
        exeFile << "not a real pe file, just for the existence check\n";
    }
    {
        std::ofstream txtFile(txtPath, std::ios::binary);
        txtFile << "not an exe\n";
    }
#ifndef _WIN32
    std::filesystem::permissions(exePath, std::filesystem::perms::owner_exec,
                                 std::filesystem::perm_options::add);
    std::filesystem::permissions(
        txtPath,
        std::filesystem::perms::owner_exec | std::filesystem::perms::group_exec |
            std::filesystem::perms::others_exec,
        std::filesystem::perm_options::remove);
#endif

    assert(IsExecutableFile(exePath.string()));
    assert(!IsExecutableFile(txtPath.string()));                       // 拡張子または実行権限が違う
    assert(!IsExecutableFile((dir / "does_not_exist.exe").string()));  // 実在しない
    assert(!IsExecutableFile(""));
    assert(!IsExecutableFile(dir.string()));  // ディレクトリは受け付けない

    std::filesystem::remove(exePath);
    std::filesystem::remove(txtPath);
}

void TestBuildAdbArgs() {
    // -s は serial があるときだけ先頭に付く。他の reverse（tcp:21000 等）には触れないよう
    // 対象はここでも常に固定の tcp:9631 だけ
    const std::vector<std::string> reverseAdd = BuildAdbReverseAddArgs("");
    assert((reverseAdd == std::vector<std::string>{"reverse", "tcp:9631", "tcp:9631"}));

    const std::vector<std::string> reverseAddWithSerial = BuildAdbReverseAddArgs("SERIAL1");
    assert((reverseAddWithSerial ==
           std::vector<std::string>{"-s", "SERIAL1", "reverse", "tcp:9631", "tcp:9631"}));

    const std::vector<std::string> reverseRemove = BuildAdbReverseRemoveArgs("SERIAL1");
    assert((reverseRemove ==
           std::vector<std::string>{"-s", "SERIAL1", "reverse", "--remove", "tcp:9631"}));

    const std::vector<std::string> startActivity = BuildAdbStartActivityArgs("");
    assert((startActivity == std::vector<std::string>{"shell", "am", "start", "-n",
                                                       "dev.uta.vellum/android.app.NativeActivity"}));

    const std::vector<std::string> setHost = BuildAdbSetHostArgs("SERIAL1", "127.0.0.1");
    assert((setHost == std::vector<std::string>{"-s", "SERIAL1", "shell", "setprop",
                                                 "debug.vellum.host", "127.0.0.1"}));

    // 空文字を渡すときは、リモートのシェルに空文字列として解釈させる 1 引数の形にする
    // （docs/usage.md の `adb shell "setprop debug.vellum.host ''"` と同じ）
    const std::vector<std::string> clearHost = BuildAdbSetHostArgs("", "");
    assert((clearHost == std::vector<std::string>{"shell", "setprop debug.vellum.host ''"}));

    const std::vector<std::string> devices = BuildAdbDevicesArgs();
    assert((devices == std::vector<std::string>{"devices"}));

    const std::vector<std::string> getProp = BuildAdbGetPropModelArgs("SERIAL1");
    assert((getProp ==
           std::vector<std::string>{"-s", "SERIAL1", "shell", "getprop", "ro.product.model"}));
}

void TestSettingsConnectionRoundTrip() {
    // 既定は USB、アドレスは未選択
    const Settings defaults = ParseSettingsIni("");
    assert(defaults.connectionMode == ConnectionMode::kUsb);
    assert(defaults.wifiBindAddress.empty());

    Settings settings;
    settings.connectionMode = ConnectionMode::kWifi;
    settings.wifiBindAddress = "192.168.1.4";
    const Settings parsed = ParseSettingsIni(SerializeSettingsIni(settings));
    assert(parsed.connectionMode == ConnectionMode::kWifi);
    assert(parsed.wifiBindAddress == "192.168.1.4");

    settings.connectionMode = ConnectionMode::kUsb;
    assert(ParseSettingsIni(SerializeSettingsIni(settings)).connectionMode == ConnectionMode::kUsb);
}

void TestSettingsConnectionRejectsBadValues() {
    // 知らない方式は既定（USB）のまま。プライベート範囲の IPv4 以外のアドレスは捨てる
    // （bind と adb shell setprop の引数に使うため、0.0.0.0 やグローバル・不正な文字列は通さない）
    const char* const badAddresses[] = {"0.0.0.0", "127.0.0.1", "8.8.8.8", "192.168.1.4; reboot",
                                        "192.168.1", "192.168.01.4", "my-pc", ""};
    for (const char* address : badAddresses) {
        const Settings parsed = ParseSettingsIni(std::string("connection_mode=bluetooth\n") +
                                                 "wifi_bind_address=" + address + "\n");
        assert(parsed.connectionMode == ConnectionMode::kUsb);
        assert(parsed.wifiBindAddress.empty());
    }
}

void TestParseIPv4Address() {
    uint8_t o[4] = {};
    assert(ParseIPv4Address("192.168.1.4", o));
    assert(o[0] == 192 && o[1] == 168 && o[2] == 1 && o[3] == 4);
    assert(ParseIPv4Address("0.0.0.0", nullptr));
    assert(ParseIPv4Address("255.255.255.255", nullptr));

    const char* const bad[] = {"",          "1.2.3",       "1.2.3.4.5", "256.1.1.1", "1.2.3.4 ",
                               " 1.2.3.4",  "01.2.3.4",    "1..3.4",    "1.2.3.",    "0x1.2.3.4",
                               "1.2.3.1000", "-1.2.3.4",   "a.b.c.d",   "1.2.3.4\n"};
    for (const char* text : bad) {
        assert(!ParseIPv4Address(text, nullptr));
    }
}

void TestIsPrivateIPv4Address() {
    assert(IsPrivateIPv4Address("10.0.0.1"));
    assert(IsPrivateIPv4Address("10.255.255.255"));
    assert(IsPrivateIPv4Address("172.16.0.1"));
    assert(IsPrivateIPv4Address("172.31.255.255"));
    assert(IsPrivateIPv4Address("192.168.0.1"));
    assert(IsPrivateIPv4Address("192.168.10.121"));

    assert(!IsPrivateIPv4Address("172.15.255.255"));
    assert(!IsPrivateIPv4Address("172.32.0.1"));
    assert(!IsPrivateIPv4Address("192.169.0.1"));
    assert(!IsPrivateIPv4Address("11.0.0.1"));
    assert(!IsPrivateIPv4Address("127.0.0.1"));
    assert(!IsPrivateIPv4Address("0.0.0.0"));
    assert(!IsPrivateIPv4Address("169.254.1.1"));  // リンクローカルは対象外
    assert(!IsPrivateIPv4Address("100.64.0.1"));   // CGNAT（Tailscale 等）も対象外
    assert(!IsPrivateIPv4Address("8.8.8.8"));
    assert(!IsPrivateIPv4Address("010.0.0.1"));
    assert(!IsPrivateIPv4Address(""));
}

void TestLanAddressList() {
    const std::vector<LanAddress> raw = {
        {"169.254.3.3", "APIPA"},
        {"192.168.1.4", "Ethernet"},
        {"8.8.8.8", "Global"},
        {"10.0.0.2", "VPN"},
        {"192.168.1.4", "Duplicate"},
    };
    const std::vector<LanAddress> filtered = FilterPrivateLanAddresses(raw);
    assert(filtered.size() == 2);
    assert(filtered[0].address == "192.168.1.4" && filtered[0].adapterName == "Ethernet");
    assert(filtered[1].address == "10.0.0.2");

    assert(FormatLanAddressLabel(filtered[0]) == "192.168.1.4（Ethernet）");
    assert(FormatLanAddressLabel({"10.0.0.2", ""}) == "10.0.0.2");

    assert(FindLanAddress(filtered, "10.0.0.2") == 1);
    assert(FindLanAddress(filtered, "10.0.0.3") == -1);

    // 保存したアドレスがあればそれ、無ければ先頭、一覧が空なら -1
    assert(SelectLanAddressIndex(filtered, "10.0.0.2") == 1);
    assert(SelectLanAddressIndex(filtered, "192.168.9.9") == 0);
    assert(SelectLanAddressIndex(filtered, "") == 0);
    assert(SelectLanAddressIndex({}, "10.0.0.2") == -1);
}

void TestBuildAdbSetPortArgs() {
    assert((BuildAdbSetPortArgs("SERIAL1", 9631) ==
            std::vector<std::string>{"-s", "SERIAL1", "shell", "setprop", "debug.vellum.port", "9631"}));
    assert((BuildAdbSetPortArgs("", 9632) ==
            std::vector<std::string>{"shell", "setprop", "debug.vellum.port", "9632"}));
    // Wi-Fi の「Quest に接続」は選んだアドレスを個別引数で渡す
    assert((BuildAdbSetHostArgs("SERIAL1", "192.168.1.4") ==
            std::vector<std::string>{"-s", "SERIAL1", "shell", "setprop", "debug.vellum.host",
                                     "192.168.1.4"}));
}

}  // namespace

int main() {
    TestSettingsRoundTrip();
    TestSettingsDefaultsOnMalformedInput();
    TestParseAdbDevices();
    TestParseAdbDevicesEmpty();
    TestParseGetPropModel();
    TestSelectQuestDeviceFound();
    TestSelectQuestDeviceNone();
    TestSelectQuestDeviceMultiple();
    TestSelectQuestDeviceEmpty();
    TestIsExecutableFile();
    TestBuildAdbArgs();
    TestSettingsConnectionRoundTrip();
    TestSettingsConnectionRejectsBadValues();
    TestParseIPv4Address();
    TestIsPrivateIPv4Address();
    TestLanAddressList();
    TestBuildAdbSetPortArgs();
    std::printf("test_gui_core: ok\n");
    return 0;
}
