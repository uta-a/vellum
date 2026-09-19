#pragma once

#include <cstdint>
#include <string>
#include <vector>

// vellum（Windows GUI、pc/gui）の下準備のうち、OS に依存しない部分だけを切り出したもの。
// 設定ファイル（ini 形式）の読み書き、adb の出力（devices・getprop）の解析、複数機器の中から
// Quest を選ぶロジック、adb に渡す固定引数の組み立てをここに置く。Win32 の CreateProcess・
// レジストリ・ファイルシステムの実アクセスは呼ばない（pc/tests から単体テストできるようにするため。
// main_window.cpp 側で実際のファイル I/O・プロセス起動と組み合わせる）

namespace vellum::gui {

// Quest との接続方式
enum class ConnectionMode {
    kUsb,   // 127.0.0.1 で待ち受け、adb reverse tcp:9631 で Quest とつなぐ（既定）
    kWifi,  // 選んだ LAN の IPv4 アドレス 1 つで待ち受け、Quest には setprop でそのアドレスを教える
};

// %APPDATA%\vellum\settings.ini に保存する設定。欠けている項目は既定値のまま
struct Settings {
    std::string monitorDeviceName;  // ListMonitors の deviceName（"\\.\DISPLAY1" 等）。空なら未選択
    bool videoMode = true;          // true: --video hevc 相当、false: 可逆（--video off）
    int videoBitrateMbps = 50;
    std::string adbPath;  // 空なら PATH → C:\ADB\adb.exe の順に自動検出する
    ConnectionMode connectionMode = ConnectionMode::kUsb;
    // Wi-Fi のときの待ち受けアドレス。プライベート範囲の IPv4 以外は読み込み時に捨てる
    // （bind と adb shell setprop の引数に使うため）。空なら未選択（一覧の先頭を使う）
    std::string wifiBindAddress;
};

// ini 形式の文字列（key=value、# で始まる行と空行は無視）を Settings にパースする。
// 解釈できない行・値は無視して既定値のまま残す（壊れた設定ファイルで起動が失敗しないように）
Settings ParseSettingsIni(const std::string& iniText);

// Settings を ini 形式の文字列にする。ParseSettingsIni でそのまま読み戻せる
std::string SerializeSettingsIni(const Settings& settings);

// `adb devices`（-l なし）の出力から、state が "device"（unauthorized・offline 等を除く）の
// シリアル番号を、出力に出てきた順で返す
std::vector<std::string> ParseAdbDevices(const std::string& output);

// `adb -s <serial> shell getprop ro.product.model` の出力からモデル名を取り出す
// （前後の空白・改行を取り除くだけ。getprop は値を 1 行返す）
std::string ParseGetPropModel(const std::string& output);

enum class QuestSelectionStatus {
    kFound,          // ちょうど 1 台見つかった
    kNoneFound,       // モデル名に "Quest" を含む機器がない
    kMultipleFound,  // 2 台以上見つかった（どれを使うか決められない）
};

struct QuestSelectionResult {
    QuestSelectionStatus status = QuestSelectionStatus::kNoneFound;
    std::string serial;  // kFound のときだけ有効
};

// adb devices で得たシリアル番号と、それぞれに対応するモデル名（同じ添字で対応）から、
// モデル名に "Quest" を含む機器をちょうど 1 台だけ選ぶ。serials と models のサイズが違えば
// 短いほうに合わせる
QuestSelectionResult SelectQuestDevice(const std::vector<std::string>& serials,
                                       const std::vector<std::string>& models);

// text が 10 進 4 組（各 1〜3 桁、0〜255、先頭 0 なし）の IPv4 アドレスか。それ以外の書き方
// （8 進・16 進・省略形・前後の空白）は受け付けない。out が非 null なら 4 バイトを入れる
bool ParseIPv4Address(const std::string& text, uint8_t out[4]);

// text がプライベート範囲（10.0.0.0/8、172.16.0.0/12、192.168.0.0/16）の IPv4 アドレスか。
// ParseIPv4Address で読めないものは false
bool IsPrivateIPv4Address(const std::string& text);

// この PC のネットワークアダプタに付いている IPv4 アドレス 1 つ
struct LanAddress {
    std::string address;      // "192.168.1.4" 等
    std::string adapterName;  // アダプタの表示名（UTF-8）
};

// OS から得たアドレスのうち、プライベート範囲の IPv4 だけを、出てきた順に重複なしで返す
std::vector<LanAddress> FilterPrivateLanAddresses(const std::vector<LanAddress>& addresses);

// コンボボックスに出す文字列（「192.168.1.4（イーサネット）」）
std::string FormatLanAddressLabel(const LanAddress& address);

// addresses の中で address と一致する要素の添字。無ければ -1
int FindLanAddress(const std::vector<LanAddress>& addresses, const std::string& address);

// 保存したアドレスが一覧にあればその添字、無ければ先頭（0）。一覧が空なら -1
int SelectLanAddressIndex(const std::vector<LanAddress>& addresses, const std::string& savedAddress);

// path が実在する通常ファイルで、拡張子が ".exe"（大小文字を無視）か。
// adb.exe のパスを設定から読むときの検証に使う（信頼できない入力として扱う）
bool IsExecutableFile(const std::string& path);

// vellum が使う固定のポートとパッケージ（docs/usage.md の手順と同じ）
constexpr uint16_t kQuestPort = 9631;
constexpr const char* kQuestActivity = "dev.uta.vellum/android.app.NativeActivity";
constexpr const char* kHostProperty = "debug.vellum.host";
constexpr const char* kPortProperty = "debug.vellum.port";

// adb に渡す引数（argv。adb.exe 自身は含まない）を組み立てる。CreateProcess に渡す前提で、
// シェル展開やクォートの解釈はしない（固定引数）。serial が空でなければ、機器を絞る -s <serial>
// を先頭に付ける。他の adb reverse（tcp:21000 等）は一切触らない（tcp:9631 だけを対象にする）
std::vector<std::string> BuildAdbReverseAddArgs(const std::string& serial);
std::vector<std::string> BuildAdbReverseRemoveArgs(const std::string& serial);
std::vector<std::string> BuildAdbStartActivityArgs(const std::string& serial);
// hostValue が空なら debug.vellum.host を未設定に戻す（docs/usage.md の
// `adb shell "setprop debug.vellum.host ''"` と同じ 1 引数の形にする。空でなければ
// `adb shell setprop debug.vellum.host <value>` の個別引数にする）
std::vector<std::string> BuildAdbSetHostArgs(const std::string& serial, const std::string& hostValue);
// `adb shell setprop debug.vellum.port <port>`（Wi-Fi の「Quest に接続」で使う）
std::vector<std::string> BuildAdbSetPortArgs(const std::string& serial, uint16_t port);
std::vector<std::string> BuildAdbDevicesArgs();
std::vector<std::string> BuildAdbGetPropModelArgs(const std::string& serial);

}  // namespace vellum::gui
