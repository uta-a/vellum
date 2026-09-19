// vellum（Windows GUI）。pc/src/server_runner.h のサーバー本体と、adb を使った Quest 接続の
// 自動化をまとめた常駐アプリ。設定ファイル・adb 出力の解析ロジックは gui_core.{h,cpp}（OS 非依存、
// pc/tests で単体テスト）に切り出してあり、ここは Win32 のウィンドウ・トレイ・プロセス起動・
// ファイル I/O だけを持つ

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
// iphlpapi.h（GetAdaptersAddresses）が使う SOCKADDR 等のため、windows.h より先に winsock2.h を読む
#include <winsock2.h>
#include <windows.h>
#include <commctrl.h>
#include <iphlpapi.h>
#include <shellapi.h>

#include <cstdlib>
#include <deque>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "frame_source.h"
#include "gui_core.h"
#include "server_runner.h"

#pragma comment(lib, "comctl32.lib")

namespace {

// --- コントロール ID ---
enum ControlId : int {
    kIdMonitorCombo = 1001,
    kIdVideoRadio,
    kIdLosslessRadio,
    kIdBitrateEdit,
    kIdStartButton,
    kIdStopButton,
    kIdConnectButton,
    kIdDisconnectButton,
    kIdAdbPathEdit,
    kIdStatusStatic,
    kIdLogList,
    kIdUsbRadio,
    kIdWifiRadio,
    kIdWifiAddressCombo,
    kIdRefreshButton,
};

enum TrayCommandId : int {
    kIdTrayOpen = 2001,
    kIdTrayStartStop,
    kIdTrayExit,
};

constexpr UINT kWmTrayCallback = WM_APP + 1;
// 2 つ目の起動から、先に動いている vellum.exe へ「前に出て」と伝えるメッセージ
constexpr UINT kWmActivateExisting = WM_APP + 2;
constexpr UINT_PTR kTimerId = 1;
constexpr UINT kTimerIntervalMs = 1000;
constexpr size_t kMaxLogLines = 500;  // ログの直近表示件数の上限

std::wstring Utf8ToWide(const std::string& text) {
    if (text.empty()) {
        return std::wstring();
    }
    const int len =
        MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring result(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(),
                        len);
    return result;
}

std::string WideToUtf8(const std::wstring& text) {
    if (text.empty()) {
        return std::string();
    }
    const int len = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                        nullptr, 0, nullptr, nullptr);
    std::string result(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(),
                        len, nullptr, nullptr);
    return result;
}

// --- 設定ファイル（%APPDATA%\vellum\settings.ini） ---

std::wstring SettingsFilePath() {
    wchar_t* appData = nullptr;
    size_t len = 0;
    if (_wdupenv_s(&appData, &len, L"APPDATA") != 0 || appData == nullptr) {
        return std::wstring();
    }
    const std::wstring dir = std::wstring(appData) + L"\\vellum";
    std::free(appData);
    CreateDirectoryW(dir.c_str(), nullptr);  // 既にあれば失敗するが無視してよい
    return dir + L"\\settings.ini";
}

vellum::gui::Settings LoadSettings() {
    const std::wstring path = SettingsFilePath();
    if (path.empty()) {
        return vellum::gui::Settings();
    }
    std::ifstream file(path.c_str(), std::ios::binary);
    if (!file) {
        return vellum::gui::Settings();
    }
    std::ostringstream buffer;
    buffer << file.rdbuf();
    return vellum::gui::ParseSettingsIni(buffer.str());
}

void SaveSettings(const vellum::gui::Settings& settings) {
    const std::wstring path = SettingsFilePath();
    if (path.empty()) {
        return;
    }
    std::ofstream file(path.c_str(), std::ios::binary | std::ios::trunc);
    if (!file) {
        return;
    }
    const std::string text = vellum::gui::SerializeSettingsIni(settings);
    file.write(text.data(), static_cast<std::streamsize>(text.size()));
}

// --- adb の実行（CreateProcess、シェル経由にしない） ---

// コマンドライン 1 引数ぶんのクォート（MSVC の argv 解釈規則に合わせる標準的な実装）
std::wstring QuoteArg(const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        return arg;
    }
    std::wstring result = L"\"";
    for (auto it = arg.begin();; ++it) {
        size_t backslashes = 0;
        while (it != arg.end() && *it == L'\\') {
            ++it;
            ++backslashes;
        }
        if (it == arg.end()) {
            result.append(backslashes * 2, L'\\');
            break;
        }
        if (*it == L'"') {
            result.append(backslashes * 2 + 1, L'\\');
            result.push_back(*it);
        } else {
            result.append(backslashes, L'\\');
            result.push_back(*it);
        }
    }
    result.push_back(L'"');
    return result;
}

struct ProcessResult {
    bool started = false;
    DWORD exitCode = 1;
    std::string output;
};

// exePath を CreateProcess の lpApplicationName に直接渡す（PATH 検索やシェル解釈を経由しない）。
// 呼び出し側は事前に exePath が実在する .exe であることを確認しておくこと
ProcessResult RunProcess(const std::wstring& exePath, const std::vector<std::string>& args,
                         DWORD timeoutMs) {
    ProcessResult result;

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE readPipe = nullptr;
    HANDLE writePipe = nullptr;
    if (!CreatePipe(&readPipe, &writePipe, &sa, 0)) {
        return result;
    }
    SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);

    std::wstring cmdLine = QuoteArg(exePath);
    for (const std::string& arg : args) {
        cmdLine += L" " + QuoteArg(Utf8ToWide(arg));
    }
    std::vector<wchar_t> cmdLineBuffer(cmdLine.begin(), cmdLine.end());
    cmdLineBuffer.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = writePipe;
    si.hStdError = writePipe;
    si.hStdInput = nullptr;

    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(exePath.c_str(), cmdLineBuffer.data(), nullptr, nullptr, TRUE,
                                   CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(writePipe);
    if (!ok) {
        CloseHandle(readPipe);
        return result;
    }
    CloseHandle(pi.hThread);

    // パイプの読み取りは別スレッドで行う。ReadFile は子プロセスが書き込み側のハンドルを
    // 持っている間ブロックし続けるので、ここに直接置くと timeoutMs を守れない
    // （子プロセスが出力せず終了もしないと、この呼び出し自体が固まってしまう）。
    // TerminateProcess で子を殺せば書き込み側のハンドルが閉じるので、この読み取りスレッドは
    // 続けて ReadFile から抜けられる
    std::string output;
    std::thread reader([readPipe, &output] {
        char chunk[4096];
        DWORD readBytes = 0;
        while (ReadFile(readPipe, chunk, sizeof(chunk), &readBytes, nullptr) && readBytes > 0) {
            output.append(chunk, readBytes);
        }
    });

    DWORD exitCode = 1;
    if (WaitForSingleObject(pi.hProcess, timeoutMs) != WAIT_OBJECT_0 ||
        !GetExitCodeProcess(pi.hProcess, &exitCode) || exitCode == STILL_ACTIVE) {
        TerminateProcess(pi.hProcess, 1);
        exitCode = 1;
    }
    reader.join();
    CloseHandle(readPipe);
    CloseHandle(pi.hProcess);

    result.started = true;
    result.exitCode = exitCode;
    result.output = std::move(output);
    return result;
}

// PATH → C:\ADB\adb.exe の順に探す。設定にパスがあり、実在する .exe ならそれを優先する
// （実在しない・.exe でないパスは信頼せず自動検出にフォールバックする）
std::wstring ResolveAdbPath(const vellum::gui::Settings& settings) {
    if (!settings.adbPath.empty() && vellum::gui::IsExecutableFile(settings.adbPath)) {
        return Utf8ToWide(settings.adbPath);
    }
    wchar_t buffer[MAX_PATH] = {};
    const DWORD n = SearchPathW(nullptr, L"adb.exe", nullptr, MAX_PATH, buffer, nullptr);
    if (n > 0 && n < MAX_PATH && vellum::gui::IsExecutableFile(WideToUtf8(buffer))) {
        return buffer;
    }
    const std::wstring fallback = L"C:\\ADB\\adb.exe";
    if (vellum::gui::IsExecutableFile(WideToUtf8(fallback))) {
        return fallback;
    }
    return std::wstring();
}

// --- Wi-Fi の待ち受けアドレス（GetAdaptersAddresses） ---

// 稼働中（OperStatus が Up）でループバック以外のアダプタに付いた IPv4 のうち、プライベート範囲の
// ものだけを返す。取得に失敗したら空
std::vector<vellum::gui::LanAddress> EnumerateLanAddresses() {
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG size = 16 * 1024;
    // IP_ADAPTER_ADDRESSES の境界に合わせるため ULONGLONG で確保する
    std::vector<ULONGLONG> buffer;
    ULONG result = ERROR_BUFFER_OVERFLOW;
    for (int attempt = 0; attempt < 3 && result == ERROR_BUFFER_OVERFLOW; ++attempt) {
        buffer.assign((size + sizeof(ULONGLONG) - 1) / sizeof(ULONGLONG), 0);
        size = static_cast<ULONG>(buffer.size() * sizeof(ULONGLONG));
        result = GetAdaptersAddresses(AF_INET, flags, nullptr,
                                      reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()), &size);
    }
    if (result != NO_ERROR) {
        return {};
    }
    std::vector<vellum::gui::LanAddress> all;
    for (const IP_ADAPTER_ADDRESSES* adapter =
             reinterpret_cast<const IP_ADAPTER_ADDRESSES*>(buffer.data());
         adapter != nullptr; adapter = adapter->Next) {
        if (adapter->OperStatus != IfOperStatusUp || adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK) {
            continue;
        }
        const std::string name =
            adapter->FriendlyName != nullptr ? WideToUtf8(adapter->FriendlyName) : std::string();
        for (const IP_ADAPTER_UNICAST_ADDRESS* unicast = adapter->FirstUnicastAddress;
             unicast != nullptr; unicast = unicast->Next) {
            const SOCKADDR* sa = unicast->Address.lpSockaddr;
            if (sa == nullptr || sa->sa_family != AF_INET) {
                continue;
            }
            const auto* bytes = reinterpret_cast<const unsigned char*>(
                &reinterpret_cast<const sockaddr_in*>(sa)->sin_addr);
            const std::string text = std::to_string(bytes[0]) + "." + std::to_string(bytes[1]) + "." +
                                     std::to_string(bytes[2]) + "." + std::to_string(bytes[3]);
            all.push_back({text, name});
        }
    }
    return vellum::gui::FilterPrivateLanAddresses(all);
}

// --- アプリ本体の状態 ---

struct AppState {
    HWND window = nullptr;
    HWND monitorCombo = nullptr;
    HWND refreshButton = nullptr;
    HWND videoRadio = nullptr;
    HWND losslessRadio = nullptr;
    HWND bitrateEdit = nullptr;
    HWND startButton = nullptr;
    HWND stopButton = nullptr;
    HWND connectButton = nullptr;
    HWND disconnectButton = nullptr;
    HWND adbPathEdit = nullptr;
    HWND statusStatic = nullptr;
    HWND logList = nullptr;
    HWND usbRadio = nullptr;
    HWND wifiRadio = nullptr;
    HWND wifiAddressCombo = nullptr;

    std::vector<qvdp::MonitorInfo> monitors;
    std::vector<vellum::gui::LanAddress> lanAddresses;  // wifiAddressCombo の項目（同じ添字）
    vellum::gui::Settings settings;
    qvdp::ServerRunner runner;
    // 開始したときの接続方式と待ち受けアドレス（状態表示用。UI スレッドだけが触る）
    vellum::gui::ConnectionMode runningMode = vellum::gui::ConnectionMode::kUsb;
    std::string runningBindAddress;

    std::mutex logMutex;
    std::deque<std::string> pendingLog;  // まだ listbox に反映していない行

    std::mutex questMutex;
    bool questConnected = false;
    std::string questSerial;  // 最後に接続に使ったシリアル（切断で使う）
    // 最後に接続したときの方式（切断の手順をこれで決める。今のラジオボタンの状態ではない）
    vellum::gui::ConnectionMode questMode = vellum::gui::ConnectionMode::kUsb;

    // adb を叩くワーカースレッド。detach せず AppState に保持し、WM_DESTROY で join する
    // （detach したまま AppState が先に破棄されると use-after-free になるため）。
    // shuttingDown を立てた後は StartWorker が新規のワーカーを起動しない
    std::mutex workerMutex;
    std::thread connectWorkerThread;
    std::thread disconnectWorkerThread;
    bool shuttingDown = false;

    NOTIFYICONDATAW trayIcon{};
    bool trayIconAdded = false;
    bool minimizedToTray = false;
};

void QueueLog(AppState* app, const std::string& line) {
    std::lock_guard<std::mutex> lock(app->logMutex);
    app->pendingLog.push_back(line);
}

void SetQuestStatus(AppState* app, bool connected, const std::string& serial,
                    vellum::gui::ConnectionMode mode = vellum::gui::ConnectionMode::kUsb) {
    std::lock_guard<std::mutex> lock(app->questMutex);
    app->questConnected = connected;
    if (connected) {
        app->questSerial = serial;
        app->questMode = mode;
    }
}

bool GetQuestStatus(AppState* app, std::string* serial, vellum::gui::ConnectionMode* mode) {
    std::lock_guard<std::mutex> lock(app->questMutex);
    if (serial) {
        *serial = app->questSerial;
    }
    if (mode) {
        *mode = app->questMode;
    }
    return app->questConnected;
}

// slot（connectWorkerThread か disconnectWorkerThread）に前回ぶんが残っていれば join してから、
// 新しいワーカーを起動する。shuttingDown が立っていれば何もしない（WM_DESTROY 中の新規起動を防ぐ）。
// スレッドは detach せず AppState に保持し、生のポインタを持ったまま AppState より長生きしないようにする
void StartWorker(AppState* app, std::thread AppState::*slot, std::function<void()> body) {
    std::lock_guard<std::mutex> lock(app->workerMutex);
    if (app->shuttingDown) {
        return;
    }
    std::thread& slotRef = app->*slot;
    if (slotRef.joinable()) {
        slotRef.join();
    }
    slotRef = std::thread(std::move(body));
}

// WM_DESTROY で呼ぶ。新規ワーカーの起動を止めてから、走っているものを畳む。
// RunProcess は timeoutMs で必ず終わるので、ここで UI スレッドが固まる時間には上限がある
void ShutdownWorkers(AppState* app) {
    std::thread connect;
    std::thread disconnect;
    {
        std::lock_guard<std::mutex> lock(app->workerMutex);
        app->shuttingDown = true;
        connect = std::move(app->connectWorkerThread);
        disconnect = std::move(app->disconnectWorkerThread);
    }
    if (connect.joinable()) {
        connect.join();
    }
    if (disconnect.joinable()) {
        disconnect.join();
    }
}

// adb reverse --remove と setprop '' を送る（切断・アプリ終了・サーバー停止のいずれからも呼ぶ）。
// Wi-Fi で接続していたときは setprop '' だけ（reverse は張っていない。Quest 側の connection.txt に
// 保存された接続先は残り、以後はそこへつなぎに行く）。
// 呼び出し側のスレッドをブロックする（既定 5 秒でタイムアウト）
void RunDisconnectAdb(const vellum::gui::Settings& settings, const std::string& serial,
                      vellum::gui::ConnectionMode mode, AppState* app) {
    const std::wstring adbPath = ResolveAdbPath(settings);
    if (adbPath.empty()) {
        QueueLog(app, "adb: not found; could not clean up the Quest connection\n");
        return;
    }
    RunProcess(adbPath, vellum::gui::BuildAdbSetHostArgs(serial, ""), 5000);
    if (mode == vellum::gui::ConnectionMode::kWifi) {
        QueueLog(app, "adb: disconnected (host cleared; the Quest keeps its saved Wi-Fi endpoint)\n");
    } else {
        RunProcess(adbPath, vellum::gui::BuildAdbReverseRemoveArgs(serial), 5000);
        QueueLog(app, "adb: disconnected (reverse removed, host cleared)\n");
    }
    SetQuestStatus(app, false, "");
}

void ConnectWorker(AppState* app, vellum::gui::Settings settings) {
    const bool wifi = settings.connectionMode == vellum::gui::ConnectionMode::kWifi;
    if (wifi) {
        // bind と setprop の引数に使うので、プライベート範囲の IPv4 であることを確かめてから渡す
        if (!vellum::gui::IsPrivateIPv4Address(settings.wifiBindAddress)) {
            QueueLog(app, "adb: select a LAN address for Wi-Fi first\n");
            return;
        }
        // 開始時と同じく、今もこの PC にあるアドレスかを確かめる。DHCP で変わった古いアドレスを
        // Quest に渡すと、そのアドレスを持つ別の端末へつなぎに行ってしまう
        if (vellum::gui::FindLanAddress(EnumerateLanAddresses(), settings.wifiBindAddress) < 0) {
            QueueLog(app, "adb: " + settings.wifiBindAddress +
                              " is no longer on this PC; select the LAN address again\n");
            return;
        }
        QueueLog(app,
                 "adb: Wi-Fi setup needs the Quest on USB (adb) this time only; after that the "
                 "Quest reconnects to the saved address without USB\n");
    }
    QueueLog(app, "adb: looking for a Quest device...\n");
    const std::wstring adbPath = ResolveAdbPath(settings);
    if (adbPath.empty()) {
        QueueLog(app, "adb: adb.exe not found (PATH or C:\\ADB\\adb.exe); check the settings\n");
        return;
    }
    const ProcessResult devices = RunProcess(adbPath, vellum::gui::BuildAdbDevicesArgs(), 5000);
    if (!devices.started) {
        QueueLog(app, "adb devices: failed to start adb.exe\n");
        return;
    }
    const std::vector<std::string> serials = vellum::gui::ParseAdbDevices(devices.output);
    if (serials.empty()) {
        QueueLog(app, "adb: no device found\n");
        return;
    }
    std::vector<std::string> models;
    models.reserve(serials.size());
    for (const std::string& serial : serials) {
        const ProcessResult model =
            RunProcess(adbPath, vellum::gui::BuildAdbGetPropModelArgs(serial), 5000);
        models.push_back(model.started ? vellum::gui::ParseGetPropModel(model.output)
                                       : std::string());
    }
    const vellum::gui::QuestSelectionResult selection =
        vellum::gui::SelectQuestDevice(serials, models);
    if (selection.status == vellum::gui::QuestSelectionStatus::kNoneFound) {
        QueueLog(app, "adb: no Quest device found among the connected devices\n");
        return;
    }
    if (selection.status == vellum::gui::QuestSelectionStatus::kMultipleFound) {
        QueueLog(app, "adb: multiple Quest devices found; connect only one at a time\n");
        return;
    }
    const std::string serial = selection.serial;
    QueueLog(app, "adb: using device " + serial + "\n");
    if (wifi) {
        // 前に USB で張った tcp:9631 の reverse が残っていれば外す（切断は最後に接続した方式でしか
        // 片付けないので、ここで外さないと残り続ける）。無ければ失敗するだけなので結果は見ない。
        // 他の reverse 転送は触らない
        RunProcess(adbPath, vellum::gui::BuildAdbReverseRemoveArgs(serial), 5000);
        // port を先に設定してから host を変え、
        // Quest が新しい host と古い port の組で一瞬つなぎに行く（保存する）時間を作らない
        const ProcessResult startActivity =
            RunProcess(adbPath, vellum::gui::BuildAdbStartActivityArgs(serial), 5000);
        if (!startActivity.started || startActivity.exitCode != 0) {
            QueueLog(app, "adb shell: failed to start the Quest app; not marking as connected\n");
            return;
        }
        const ProcessResult setPort = RunProcess(
            adbPath, vellum::gui::BuildAdbSetPortArgs(serial, vellum::gui::kQuestPort), 5000);
        if (!setPort.started || setPort.exitCode != 0) {
            QueueLog(app, "adb shell: failed to set debug.vellum.port; not marking as connected\n");
            return;
        }
        const ProcessResult setHost = RunProcess(
            adbPath, vellum::gui::BuildAdbSetHostArgs(serial, settings.wifiBindAddress), 5000);
        if (!setHost.started || setHost.exitCode != 0) {
            QueueLog(app, "adb shell: failed to set debug.vellum.host; not marking as connected\n");
            return;
        }
        QueueLog(app, "adb: connected (Wi-Fi, host=" + settings.wifiBindAddress + ", port=" +
                          std::to_string(vellum::gui::kQuestPort) +
                          "; the Quest saves this endpoint, USB can be unplugged)\n");
        SetQuestStatus(app, true, serial, vellum::gui::ConnectionMode::kWifi);
        return;
    }
    const ProcessResult reverseAdd =
        RunProcess(adbPath, vellum::gui::BuildAdbReverseAddArgs(serial), 5000);
    if (!reverseAdd.started || reverseAdd.exitCode != 0) {
        QueueLog(app, "adb reverse: failed to forward tcp:9631; not marking as connected\n");
        return;
    }
    const ProcessResult startActivity =
        RunProcess(adbPath, vellum::gui::BuildAdbStartActivityArgs(serial), 5000);
    if (!startActivity.started || startActivity.exitCode != 0) {
        QueueLog(app, "adb shell: failed to start the Quest app; not marking as connected\n");
        return;
    }
    const ProcessResult setHost =
        RunProcess(adbPath, vellum::gui::BuildAdbSetHostArgs(serial, "127.0.0.1"), 5000);
    if (!setHost.started || setHost.exitCode != 0) {
        QueueLog(app, "adb shell: failed to set debug.vellum.host; not marking as connected\n");
        return;
    }
    QueueLog(app, "adb: connected (reverse tcp:9631, host=127.0.0.1)\n");
    SetQuestStatus(app, true, serial, vellum::gui::ConnectionMode::kUsb);
}

void DisconnectWorker(AppState* app, vellum::gui::Settings settings) {
    std::string serial;
    vellum::gui::ConnectionMode mode = vellum::gui::ConnectionMode::kUsb;
    if (!GetQuestStatus(app, &serial, &mode)) {
        QueueLog(app, "adb: not connected\n");
        return;
    }
    RunDisconnectAdb(settings, serial, mode, app);
}

// --- サーバーの開始・停止 ---

// モニタを列挙し直してコンボボックスに入れる。preferred（デバイス名）が今もあればそれを、
// 無ければプライマリ（index 0）を選ぶ
void FillMonitorCombo(AppState* app, const std::string& preferred) {
    std::string error;
    app->monitors.clear();
    if (!qvdp::ListMonitors(&app->monitors, &error)) {
        QueueLog(app, "monitors: " + error + "\n");
    }
    SendMessageW(app->monitorCombo, CB_RESETCONTENT, 0, 0);
    int selected = -1;
    for (size_t i = 0; i < app->monitors.size(); ++i) {
        const qvdp::MonitorInfo& monitor = app->monitors[i];
        wchar_t text[128];
        swprintf_s(text, L"%hs  %dx%d%hs", monitor.deviceName.c_str(), monitor.width, monitor.height,
                   monitor.primary ? " (primary)" : "");
        SendMessageW(app->monitorCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text));
        if (selected < 0 && monitor.deviceName == preferred) {
            selected = static_cast<int>(i);
        }
    }
    if (selected < 0 && !app->monitors.empty()) {
        selected = 0;
    }
    if (selected >= 0) {
        SendMessageW(app->monitorCombo, CB_SETCURSEL, static_cast<WPARAM>(selected), 0);
    }
}

int SelectedMonitorIndex(AppState* app) {
    const LRESULT sel = SendMessageW(app->monitorCombo, CB_GETCURSEL, 0, 0);
    if (sel == CB_ERR || sel < 0 || static_cast<size_t>(sel) >= app->monitors.size()) {
        return -1;
    }
    return static_cast<int>(sel);
}

void ReadSettingsFromControls(AppState* app) {
    const int index = SelectedMonitorIndex(app);
    app->settings.monitorDeviceName =
        index >= 0 ? app->monitors[static_cast<size_t>(index)].deviceName : std::string();
    app->settings.videoMode = SendMessageW(app->videoRadio, BM_GETCHECK, 0, 0) == BST_CHECKED;

    wchar_t bitrateText[16] = {};
    GetWindowTextW(app->bitrateEdit, bitrateText, static_cast<int>(std::size(bitrateText)));
    const int bitrate = _wtoi(bitrateText);
    app->settings.videoBitrateMbps =
        std::max(qvdp::kMinVideoBitrateMbps, std::min(qvdp::kMaxVideoBitrateMbps, bitrate));

    wchar_t adbPathText[MAX_PATH] = {};
    GetWindowTextW(app->adbPathEdit, adbPathText, static_cast<int>(std::size(adbPathText)));
    app->settings.adbPath = WideToUtf8(adbPathText);

    app->settings.connectionMode = SendMessageW(app->wifiRadio, BM_GETCHECK, 0, 0) == BST_CHECKED
                                       ? vellum::gui::ConnectionMode::kWifi
                                       : vellum::gui::ConnectionMode::kUsb;
    // 一覧が空（アダプタが一時的に落ちている等）のときは、保存していたアドレスを消さずに残す
    const LRESULT addressSel = SendMessageW(app->wifiAddressCombo, CB_GETCURSEL, 0, 0);
    if (addressSel != CB_ERR && addressSel >= 0 &&
        static_cast<size_t>(addressSel) < app->lanAddresses.size()) {
        app->settings.wifiBindAddress = app->lanAddresses[static_cast<size_t>(addressSel)].address;
    }
}

// この PC の LAN アドレスを列挙し直してコンボボックスに入れる。preferred があればそれを、
// 無ければ先頭を選ぶ
void FillLanAddressCombo(AppState* app, const std::string& preferred) {
    app->lanAddresses = EnumerateLanAddresses();
    SendMessageW(app->wifiAddressCombo, CB_RESETCONTENT, 0, 0);
    for (const vellum::gui::LanAddress& address : app->lanAddresses) {
        SendMessageW(app->wifiAddressCombo, CB_ADDSTRING, 0,
                     reinterpret_cast<LPARAM>(
                         Utf8ToWide(vellum::gui::FormatLanAddressLabel(address)).c_str()));
    }
    const int index = vellum::gui::SelectLanAddressIndex(app->lanAddresses, preferred);
    if (index >= 0) {
        SendMessageW(app->wifiAddressCombo, CB_SETCURSEL, static_cast<WPARAM>(index), 0);
    }
}

// サーバーの設定（モニタ・動画/可逆・ビットレート・接続方式・待ち受けアドレス）の入力可否。
// 実行中は変えられない。待ち受けアドレスは Wi-Fi を選んでいるときだけ
void SetServerSettingsEnabled(AppState* app, bool enabled) {
    EnableWindow(app->monitorCombo, enabled);
    EnableWindow(app->refreshButton, enabled);
    EnableWindow(app->videoRadio, enabled);
    EnableWindow(app->losslessRadio, enabled);
    EnableWindow(app->bitrateEdit, enabled);
    EnableWindow(app->usbRadio, enabled);
    EnableWindow(app->wifiRadio, enabled);
    const bool wifi = SendMessageW(app->wifiRadio, BM_GETCHECK, 0, 0) == BST_CHECKED;
    EnableWindow(app->wifiAddressCombo, enabled && wifi);
}

void OnStartClicked(AppState* app) {
    ReadSettingsFromControls(app);
    SaveSettings(app->settings);

    const int index = SelectedMonitorIndex(app);
    if (index < 0) {
        QueueLog(app, "start: select a monitor first\n");
        return;
    }

    // USB は常にループバック。Wi-Fi は選んだ LAN の IPv4 1 つだけ（0.0.0.0 は使わない）
    std::string bindAddress = "127.0.0.1";
    const bool wifi = app->settings.connectionMode == vellum::gui::ConnectionMode::kWifi;
    if (wifi) {
        const std::string selected = app->settings.wifiBindAddress;
        // 選んだアドレスが今もこの PC にあるか確かめる（アダプタが切れた・DHCP で変わった等）。
        // 一覧も最新にしておく（無ければ先頭が選ばれるので、確かめてからもう一度「開始」を押す）
        FillLanAddressCombo(app, selected);
        if (!vellum::gui::IsPrivateIPv4Address(selected) ||
            vellum::gui::FindLanAddress(app->lanAddresses, selected) < 0) {
            QueueLog(app, "start: the selected LAN address (" +
                              (selected.empty() ? std::string("none") : selected) +
                              ") is not on this PC now; check the list and start again\n");
            return;
        }
        bindAddress = selected;
    }

    qvdp::ServerConfig config;
    config.bindAddress = bindAddress;
    config.port = vellum::gui::kQuestPort;
    config.captureMonitors = {index};
    config.video = app->settings.videoMode ? qvdp::VideoMode::kHevc : qvdp::VideoMode::kOff;
    config.videoBitrateMbps = app->settings.videoBitrateMbps;

    std::string error;
    if (!app->runner.Start(config, &error)) {
        QueueLog(app, "start failed: " + error + "\n");
        return;
    }
    if (wifi) {
        QueueLog(app, "warning: LAN に公開中（平文・認証なし） " + bindAddress + ":" +
                          std::to_string(vellum::gui::kQuestPort) + "\n");
    }
    app->runningMode = app->settings.connectionMode;
    app->runningBindAddress = bindAddress;
    EnableWindow(app->startButton, FALSE);
    EnableWindow(app->stopButton, TRUE);
    SetServerSettingsEnabled(app, false);
}

void OnStopClicked(AppState* app) {
    app->runner.Stop();
    EnableWindow(app->startButton, TRUE);
    EnableWindow(app->stopButton, FALSE);
    SetServerSettingsEnabled(app, true);

    // サーバー停止時も Quest 側の reverse と host を後片付けする
    std::string serial;
    vellum::gui::ConnectionMode mode = vellum::gui::ConnectionMode::kUsb;
    if (GetQuestStatus(app, &serial, &mode)) {
        vellum::gui::Settings settings = app->settings;
        StartWorker(app, &AppState::disconnectWorkerThread, [app, settings, serial, mode] {
            RunDisconnectAdb(settings, serial, mode, app);
        });
    }
}

// --- ウィンドウ・トレイ ---

void UpdateTrayTip(AppState* app, const wchar_t* text) {
    wcsncpy_s(app->trayIcon.szTip, text, _TRUNCATE);
    if (app->trayIconAdded) {
        Shell_NotifyIconW(NIM_MODIFY, &app->trayIcon);
    }
}

void ShowTrayMenu(AppState* app) {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, kIdTrayOpen, L"開く");
    const bool running = app->runner.IsRunning();
    AppendMenuW(menu, MF_STRING, kIdTrayStartStop, running ? L"停止" : L"開始");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kIdTrayExit, L"終了");

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(app->window);  // メニューを閉じたときに他ウィンドウへ切り替わらないように
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, app->window, nullptr);
    DestroyMenu(menu);
}

void RestoreFromTray(AppState* app) {
    ShowWindow(app->window, SW_SHOW);
    ShowWindow(app->window, SW_RESTORE);
    SetForegroundWindow(app->window);
    app->minimizedToTray = false;
}

void MinimizeToTray(AppState* app) {
    ShowWindow(app->window, SW_HIDE);
    app->minimizedToTray = true;
}

// 統計・ログを 1 秒ごとに画面へ反映する
void OnTimerTick(AppState* app) {
    const qvdp::ServerRunnerStats stats = app->runner.GetStats();
    wchar_t status[256];
    if (!stats.running) {
        swprintf_s(status, L"stopped");
    } else if (!stats.connected) {
        if (app->runningMode == vellum::gui::ConnectionMode::kWifi) {
            // Quest に接続先を覚えさせるのは adb の setprop なので、初回だけ USB が要る
            swprintf_s(status, L"listening on %hs:%u (Wi-Fi; 初回は USB で「Quest に接続」)",
                       app->runningBindAddress.c_str(),
                       static_cast<unsigned>(vellum::gui::kQuestPort));
        } else {
            swprintf_s(status, L"listening (waiting for Quest)");
        }
    } else {
        wchar_t rttText[32];
        if (stats.rttMs >= 0) {
            swprintf_s(rttText, L"%.1fms", stats.rttMs);
        } else {
            wcscpy_s(rttText, L"-");
        }
        swprintf_s(status, 256,
                   L"connected  mode=%hs  fps=%.1f  sent=%.1f KiB/s  rtt=%s  total=%.1fms%s",
                   stats.mode.c_str(), stats.sentFps, stats.sentKiBps, rttText,
                   stats.totalLatencyMs >= 0 ? stats.totalLatencyMs : 0.0,
                   stats.idle ? L"  (idle)" : L"");
    }
    SetWindowTextW(app->statusStatic, status);
    UpdateTrayTip(app, stats.running ? L"vellum (running)" : L"vellum (stopped)");

    if (stats.sourceFailed) {
        // 画面の出どころが失われて内部スレッドが止まった。ボタンの状態を合わせる
        EnableWindow(app->startButton, TRUE);
        EnableWindow(app->stopButton, FALSE);
        SetServerSettingsEnabled(app, true);
    }

    std::deque<std::string> lines;
    {
        std::lock_guard<std::mutex> lock(app->logMutex);
        lines.swap(app->pendingLog);
    }
    for (const std::string& line : lines) {
        // 行の末尾の改行は listbox の 1 項目 1 行にそぐわないので落とす
        std::string trimmed = line;
        while (!trimmed.empty() && (trimmed.back() == '\n' || trimmed.back() == '\r')) {
            trimmed.pop_back();
        }
        if (trimmed.empty()) {
            continue;
        }
        SendMessageW(app->logList, LB_ADDSTRING, 0,
                    reinterpret_cast<LPARAM>(Utf8ToWide(trimmed).c_str()));
    }
    if (!lines.empty()) {
        LRESULT count = SendMessageW(app->logList, LB_GETCOUNT, 0, 0);
        while (count > static_cast<LRESULT>(kMaxLogLines)) {
            SendMessageW(app->logList, LB_DELETESTRING, 0, 0);
            --count;
        }
        SendMessageW(app->logList, LB_SETTOPINDEX, static_cast<WPARAM>(count - 1), 0);
    }
}

void CreateControls(AppState* app, HWND window) {
    const HINSTANCE instance = reinterpret_cast<HINSTANCE>(GetWindowLongPtr(window, GWLP_HINSTANCE));
    auto createStatic = [&](const wchar_t* text, int x, int y, int w, int h) {
        CreateWindowExW(0, L"STATIC", text, WS_CHILD | WS_VISIBLE, x, y, w, h, window, nullptr,
                        instance, nullptr);
    };

    createStatic(L"モニタ:", 12, 14, 80, 18);
    app->monitorCombo = CreateWindowExW(0, L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST,
                                        100, 10, 250, 200, window,
                                        reinterpret_cast<HMENU>(kIdMonitorCombo), instance, nullptr);
    // モニタ（仮想モニタの有効/無効など）と LAN アドレスの一覧を取り直す
    app->refreshButton = CreateWindowExW(0, L"BUTTON", L"更新", WS_CHILD | WS_VISIBLE, 356, 9, 64, 24,
                                         window, reinterpret_cast<HMENU>(kIdRefreshButton), instance,
                                         nullptr);

    app->videoRadio =
        CreateWindowExW(0, L"BUTTON", L"動画（HEVC、既定）",
                        WS_CHILD | WS_VISIBLE | WS_GROUP | BS_AUTORADIOBUTTON,
                        12, 44, 200, 20, window, reinterpret_cast<HMENU>(kIdVideoRadio), instance,
                        nullptr);
    app->losslessRadio =
        CreateWindowExW(0, L"BUTTON", L"可逆差分", WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON, 220,
                        44, 120, 20, window, reinterpret_cast<HMENU>(kIdLosslessRadio), instance,
                        nullptr);

    createStatic(L"ビットレート (Mbps):", 12, 72, 140, 18);
    app->bitrateEdit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"50",
                                       WS_CHILD | WS_VISIBLE | ES_NUMBER, 160, 70, 60, 22, window,
                                       reinterpret_cast<HMENU>(kIdBitrateEdit), instance, nullptr);

    // 接続方式。WS_GROUP で動画/可逆のラジオとは別のグループにし、直後の待ち受けアドレスの
    // ラベルにも WS_GROUP を付けてグループを閉じる
    createStatic(L"接続:", 12, 102, 80, 18);
    app->usbRadio = CreateWindowExW(0, L"BUTTON", L"USB（既定）",
                                    WS_CHILD | WS_VISIBLE | WS_GROUP | BS_AUTORADIOBUTTON, 100, 100,
                                    110, 20, window, reinterpret_cast<HMENU>(kIdUsbRadio), instance,
                                    nullptr);
    app->wifiRadio = CreateWindowExW(0, L"BUTTON", L"Wi-Fi", WS_CHILD | WS_VISIBLE | BS_AUTORADIOBUTTON,
                                     220, 100, 100, 20, window,
                                     reinterpret_cast<HMENU>(kIdWifiRadio), instance, nullptr);
    CreateWindowExW(0, L"STATIC", L"待ち受けアドレス:", WS_CHILD | WS_VISIBLE | WS_GROUP, 12, 130, 120,
                    18, window, nullptr, instance, nullptr);
    app->wifiAddressCombo =
        CreateWindowExW(0, L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | WS_DISABLED | CBS_DROPDOWNLIST,
                        140, 126, 280, 200, window, reinterpret_cast<HMENU>(kIdWifiAddressCombo),
                        instance, nullptr);

    app->startButton = CreateWindowExW(0, L"BUTTON", L"開始", WS_CHILD | WS_VISIBLE, 12, 160, 100,
                                       28, window, reinterpret_cast<HMENU>(kIdStartButton),
                                       instance, nullptr);
    app->stopButton = CreateWindowExW(0, L"BUTTON", L"停止", WS_CHILD | WS_VISIBLE | WS_DISABLED,
                                      120, 160, 100, 28, window,
                                      reinterpret_cast<HMENU>(kIdStopButton), instance, nullptr);

    createStatic(L"adb のパス（空なら自動検出）:", 12, 200, 200, 18);
    app->adbPathEdit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                       WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 12, 220, 408, 22,
                                       window, reinterpret_cast<HMENU>(kIdAdbPathEdit), instance,
                                       nullptr);

    app->connectButton = CreateWindowExW(0, L"BUTTON", L"Quest に接続", WS_CHILD | WS_VISIBLE, 12,
                                         250, 130, 28, window,
                                         reinterpret_cast<HMENU>(kIdConnectButton), instance,
                                         nullptr);
    app->disconnectButton =
        CreateWindowExW(0, L"BUTTON", L"切断", WS_CHILD | WS_VISIBLE, 150, 250, 100, 28, window,
                        reinterpret_cast<HMENU>(kIdDisconnectButton), instance, nullptr);

    app->statusStatic = CreateWindowExW(0, L"STATIC", L"stopped", WS_CHILD | WS_VISIBLE, 12, 288,
                                        408, 20, window, reinterpret_cast<HMENU>(kIdStatusStatic),
                                        instance, nullptr);

    createStatic(L"ログ:", 12, 312, 80, 18);
    app->logList = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", L"",
                                   WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOSEL | LBS_NOTIFY, 12,
                                   332, 408, 220, window, reinterpret_cast<HMENU>(kIdLogList),
                                   instance, nullptr);

    const HFONT font = reinterpret_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
    HWND children[] = {app->monitorCombo, app->refreshButton, app->videoRadio, app->losslessRadio, app->bitrateEdit,
                       app->startButton,  app->stopButton,  app->adbPathEdit,  app->connectButton,
                       app->disconnectButton, app->statusStatic, app->logList,
                       app->usbRadio, app->wifiRadio, app->wifiAddressCombo};
    for (HWND child : children) {
        SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
    }
}

void ApplySettingsToControls(AppState* app) {
    FillMonitorCombo(app, app->settings.monitorDeviceName);
    SendMessageW(app->settings.videoMode ? app->videoRadio : app->losslessRadio, BM_SETCHECK,
                BST_CHECKED, 0);
    SetWindowTextW(app->bitrateEdit, std::to_wstring(app->settings.videoBitrateMbps).c_str());
    SetWindowTextW(app->adbPathEdit, Utf8ToWide(app->settings.adbPath).c_str());
    const bool wifi = app->settings.connectionMode == vellum::gui::ConnectionMode::kWifi;
    SendMessageW(wifi ? app->wifiRadio : app->usbRadio, BM_SETCHECK, BST_CHECKED, 0);
    // 保存したアドレスが今は無ければ先頭を選ぶ
    FillLanAddressCombo(app, app->settings.wifiBindAddress);
    SetServerSettingsEnabled(app, true);
}

LRESULT CALLBACK WndProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    AppState* app = reinterpret_cast<AppState*>(GetWindowLongPtr(window, GWLP_USERDATA));

    switch (message) {
        case WM_CREATE: {
            auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
            app = reinterpret_cast<AppState*>(create->lpCreateParams);
            SetWindowLongPtr(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
            app->window = window;

            CreateControls(app, window);
            app->settings = LoadSettings();
            ApplySettingsToControls(app);

            app->runner.SetLogCallback([app](const std::string& line) { QueueLog(app, line); });
            app->runner.SetErrorCallback([app](const std::string& line) { QueueLog(app, line); });

            app->trayIcon.cbSize = sizeof(NOTIFYICONDATAW);
            app->trayIcon.hWnd = window;
            app->trayIcon.uID = 1;
            app->trayIcon.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
            app->trayIcon.uCallbackMessage = kWmTrayCallback;
            app->trayIcon.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
            wcscpy_s(app->trayIcon.szTip, L"vellum");
            app->trayIconAdded = Shell_NotifyIconW(NIM_ADD, &app->trayIcon) != FALSE;
            if (!app->trayIconAdded) {
                QueueLog(app,
                        "tray: failed to add the notification icon; the close button will exit "
                        "normally\n");
            }

            SetTimer(window, kTimerId, kTimerIntervalMs, nullptr);
            return 0;
        }
        case WM_COMMAND: {
            if (app == nullptr) {
                break;
            }
            const int id = LOWORD(wParam);
            switch (id) {
                case kIdRefreshButton: {
                    // 選んでいたモニタと待ち受けアドレスは、今もあれば選んだままにする
                    ReadSettingsFromControls(app);
                    FillMonitorCombo(app, app->settings.monitorDeviceName);
                    FillLanAddressCombo(app, app->settings.wifiBindAddress);
                    QueueLog(app, "monitors: " + std::to_string(app->monitors.size()) +
                                      " found; LAN addresses: " +
                                      std::to_string(app->lanAddresses.size()) + " found\n");
                    return 0;
                }
                case kIdStartButton:
                    OnStartClicked(app);
                    return 0;
                case kIdStopButton:
                    OnStopClicked(app);
                    return 0;
                case kIdConnectButton: {
                    ReadSettingsFromControls(app);
                    SaveSettings(app->settings);
                    vellum::gui::Settings settings = app->settings;
                    StartWorker(app, &AppState::connectWorkerThread,
                               [app, settings] { ConnectWorker(app, settings); });
                    return 0;
                }
                case kIdUsbRadio:
                case kIdWifiRadio:
                    if (HIWORD(wParam) == BN_CLICKED) {
                        if (id == kIdWifiRadio) {
                            // アダプタの状態が変わっているかもしれないので、選び直すたびに列挙し直す
                            ReadSettingsFromControls(app);
                            FillLanAddressCombo(app, app->settings.wifiBindAddress);
                            if (app->lanAddresses.empty()) {
                                QueueLog(app, "wifi: no private IPv4 address (10/8, 172.16/12, "
                                              "192.168/16) found on this PC\n");
                            }
                        }
                        SetServerSettingsEnabled(app, !app->runner.IsRunning());
                    }
                    return 0;
                case kIdDisconnectButton: {
                    vellum::gui::Settings settings = app->settings;
                    StartWorker(app, &AppState::disconnectWorkerThread,
                               [app, settings] { DisconnectWorker(app, settings); });
                    return 0;
                }
                case kIdTrayOpen:
                    RestoreFromTray(app);
                    return 0;
                case kIdTrayStartStop:
                    if (app->runner.IsRunning()) {
                        OnStopClicked(app);
                    } else {
                        OnStartClicked(app);
                    }
                    return 0;
                case kIdTrayExit:
                    DestroyWindow(window);
                    return 0;
                default:
                    break;
            }
            break;
        }
        case WM_TIMER:
            if (app != nullptr && wParam == kTimerId) {
                OnTimerTick(app);
            }
            return 0;
        case kWmActivateExisting:
            // 2 つ目の vellum.exe が起動されたので、トレイにいても前に出す
            RestoreFromTray(app);
            return 0;
        case kWmTrayCallback:
            if (app == nullptr) {
                break;
            }
            if (lParam == WM_LBUTTONDBLCLK) {
                RestoreFromTray(app);
            } else if (lParam == WM_RBUTTONUP) {
                ShowTrayMenu(app);
            }
            return 0;
        case WM_SYSCOMMAND:
            if (app != nullptr && (wParam & 0xFFF0) == SC_MINIMIZE) {
                MinimizeToTray(app);
                return 0;
            }
            break;
        case WM_CLOSE:
            // 閉じるでは終了せずトレイに収める（終了はトレイメニューの「終了」から）。
            // トレイアイコンを出せていなければそこへ戻る手段がないので、通常どおり終了する
            if (app != nullptr && app->trayIconAdded) {
                MinimizeToTray(app);
                return 0;
            }
            DestroyWindow(window);
            return 0;
        case WM_DESTROY: {
            if (app != nullptr) {
                KillTimer(window, kTimerId);
                ReadSettingsFromControls(app);
                SaveSettings(app->settings);
                app->runner.Stop();
                // 新規ワーカーの起動を止めてから、走っている connect/disconnect ワーカーを畳む
                // （detach したままだと、この後の AppState 破棄で use-after-free になるため）
                ShutdownWorkers(app);
                std::string serial;
                vellum::gui::ConnectionMode mode = vellum::gui::ConnectionMode::kUsb;
                if (GetQuestStatus(app, &serial, &mode)) {
                    RunDisconnectAdb(app->settings, serial, mode, app);
                }
                if (app->trayIconAdded) {
                    Shell_NotifyIconW(NIM_DELETE, &app->trayIcon);
                    app->trayIconAdded = false;
                }
            }
            PostQuitMessage(0);
            return 0;
        }
        default:
            break;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, LPWSTR, int showCommand) {
    const wchar_t kClassName[] = L"VellumMainWindow";

    // 多重起動しない。既に動いていれば（トレイに隠れていても）そのウィンドウを前に出して終わる。
    // ミューテックスはプロセス終了時に OS が閉じるので、明示的には閉じない
    HANDLE singleInstance = CreateMutexW(nullptr, FALSE, L"Local\\vellum-gui-single-instance");
    if (singleInstance != nullptr && GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND existing = FindWindowW(kClassName, nullptr);
        if (existing != nullptr) {
            DWORD existingProcess = 0;
            GetWindowThreadProcessId(existing, &existingProcess);
            // 起動したばかりのこちらが持つ前面化の権利を、先に動いている側へ渡す
            AllowSetForegroundWindow(existingProcess);
            PostMessageW(existing, kWmActivateExisting, 0, 0);
        }
        return 0;
    }

    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES;
    InitCommonControlsEx(&icc);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.lpszClassName = kClassName;
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    RegisterClassExW(&wc);

    auto app = std::make_unique<AppState>();
    HWND window = CreateWindowExW(0, kClassName, L"vellum", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU |
                                                                WS_MINIMIZEBOX,
                                  CW_USEDEFAULT, CW_USEDEFAULT, 450, 600, nullptr, nullptr,
                                  instance, app.get());
    if (window == nullptr) {
        return 1;
    }
    ShowWindow(window, showCommand);
    UpdateWindow(window);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}
