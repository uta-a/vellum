// vellum（GUI）の OS 非依存ロジック（設定ファイルの読み書き、adb 出力の解析、Quest 選択、
// adb の固定引数の組み立て）を確認する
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

    assert(IsExecutableFile(exePath.string()));
    assert(!IsExecutableFile(txtPath.string()));                       // 拡張子が違う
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
    std::printf("test_gui_core: ok\n");
    return 0;
}
