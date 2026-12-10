// Windows.Graphics.Capture による実モニタのキャプチャ。
//
// 流れ:
//   1. FrameArrived（フレームプールのワーカースレッド）で最新フレームだけを手元に残し、
//      WaitForFrame で待っているメインスレッドを起こす
//   2. Frame（メインスレッド）がそれを受け取り、staging テクスチャへコピー → Map で読み戻す
//   3. 行ピッチを詰めて BGRA8 の width*height*4 にし、差分検出（UpdateChangedTiles）に任せる
//
// 変化領域（Direct3D11CaptureFrame.DirtyRegions、Windows 11 24H2 以降）は --dirty-regions を
// 指定したときだけ使う。使うときは、それに重なるタイルだけを読み戻し、DirtyRects で呼び出し側に
// 比較範囲として渡す。取れない環境・セッションの張り直し直後・フレームを取りこぼした後は画面全体を読む。
// 読み戻さなかったフレームの変化領域は、次に読み戻すフレームの変化領域に足し合わせる。
// 既定で使わないのは、実測（Windows 11 26200）で変化領域に含まれない変化があったため
// （タスクバーの行や画面右端など）。その取りこぼしは、最後に画面全体を読んでから 5 秒で直す。
// 部分的に読み戻すたびにフレームを GPU 上の控え（lastFrame_）に写しておき、5 秒たっても
// 新しいフレームが来なければ（画面が止まっていれば）控えから画面全体を読み戻す。
//
// D3D11 の immediate context に触るのはメインスレッドだけ。FrameArrived 側はフレームの
// 受け渡しとプールの作り直ししかしないので、ID3D10Multithread による排他は要らない。
//
// 障害からの復帰もメインスレッド（Frame の中）で行う。
//   - モニタが外れた（GraphicsCaptureItem.Closed）: 起動時に決まったデバイス名（\\.\DISPLAY2 等）の
//     モニタが戻るまで 2 秒ごとに探し、見つかったら開き直す。別のモニタには切り替えない
//   - D3D デバイスを失った（DXGI_ERROR_DEVICE_REMOVED / RESET）: デバイス・プール・セッションを
//     作り直す。デバイスを作り直せなければ kFailed にして、呼び出し側に終了させる
//
// C++/WinRT は Windows SDK 同梱のヘッダを使う。/std:c++17 のまま、コルーチン（co_await）は使わない。

#include "frame_source.h"

// windows.h の min/max マクロが std::max とぶつかるので止める
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <unknwn.h>

#include <d3d11.h>
#include <dxgi.h>
#include <inspectable.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Security.Authorization.AppCapabilityAccess.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <map>
#include <mutex>
#include <set>
#include <thread>

#include "multi_screen.h"
#include "tiles.h"

namespace qvdp {
namespace {

namespace wgc = winrt::Windows::Graphics::Capture;
namespace wgd = winrt::Windows::Graphics::DirectX;
using AccessStatus = winrt::Windows::Security::Authorization::AppCapabilityAccess::AppCapabilityAccessStatus;
using DxgiInterfaceAccess = ::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess;
using Clock = std::chrono::steady_clock;

// フレームプールのバッファ数。FrameArrived では最新 1 枚しか持たないので、
// 残り 1 枚で次のフレームを受けられる
constexpr int kPoolBuffers = 2;
constexpr auto kFirstFrameTimeout = std::chrono::seconds(1);
// モニタが外れたときに開き直しを試す間隔
constexpr auto kReopenInterval = std::chrono::seconds(2);
// D3D デバイスを作り直す試行。失敗が続けば復旧不能とする。
// 作り直した直後にまた失ったときも、この間隔を空けてから次を試す（空回りしない）
constexpr int kDeviceRecreateAttempts = 3;
constexpr auto kDeviceRecreateDelay = std::chrono::seconds(1);
// WGC のフレーム間隔の下限（GraphicsCaptureSession.MinUpdateInterval）。既定の間引きをなくす
constexpr std::chrono::milliseconds kMinUpdateInterval(1);
// 変化領域がこれより細かく分かれていたら、数えるより画面全体を読むほうが早いので全体に切り替える
constexpr size_t kMaxDirtyRects = 1024;
// 変化領域だけを読み戻していても、この間隔で画面全体を読み戻して比べ直す
constexpr auto kFullReadbackInterval = std::chrono::seconds(5);

struct MonitorEntry {
    HMONITOR handle = nullptr;
    MonitorInfo info;
};

std::string Narrow(const wchar_t* text) {
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (bytes <= 1) {
        return std::string();
    }
    std::string result(static_cast<size_t>(bytes - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, result.data(), bytes, nullptr, nullptr);
    return result;
}

BOOL CALLBACK EnumMonitorProc(HMONITOR monitor, HDC, LPRECT, LPARAM data) {
    auto* entries = reinterpret_cast<std::vector<MonitorEntry>*>(data);
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, &info)) {
        return TRUE;
    }
    MonitorEntry entry;
    entry.handle = monitor;
    entry.info.deviceName = Narrow(info.szDevice);
    entry.info.primary = (info.dwFlags & MONITORINFOF_PRIMARY) != 0;
    // rcMonitor は DPI 非対応プロセスだと拡大率で割られた値になるので、表示モードの値を使う。
    // dmPelsWidth/Height は回転後の向き（縦置きなら幅 < 高さ）
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode)) {
        entry.info.width = static_cast<int>(mode.dmPelsWidth);
        entry.info.height = static_cast<int>(mode.dmPelsHeight);
    } else {
        entry.info.width = info.rcMonitor.right - info.rcMonitor.left;
        entry.info.height = info.rcMonitor.bottom - info.rcMonitor.top;
    }
    entries->push_back(entry);
    return TRUE;
}

bool EnumMonitors(std::vector<MonitorEntry>* entries, std::string* error) {
    entries->clear();
    if (!EnumDisplayMonitors(nullptr, nullptr, EnumMonitorProc,
                             reinterpret_cast<LPARAM>(entries))) {
        *error = "EnumDisplayMonitors failed: " + std::to_string(GetLastError());
        return false;
    }
    if (entries->empty()) {
        *error = "no monitor found";
        return false;
    }
    // 主モニタを index 0 に置く。残りは列挙順のまま
    std::stable_partition(entries->begin(), entries->end(),
                          [](const MonitorEntry& entry) { return entry.info.primary; });
    return true;
}

// index 番目のモニタを探す。外れていれば false
bool FindMonitor(int index, MonitorEntry* entry, std::string* error) {
    std::vector<MonitorEntry> entries;
    if (!EnumMonitors(&entries, error)) {
        return false;
    }
    if (index < 0 || static_cast<size_t>(index) >= entries.size()) {
        *error = "monitor index " + std::to_string(index) + " is out of range (0.." +
                 std::to_string(entries.size() - 1) + "); see --list-monitors";
        return false;
    }
    *entry = entries[static_cast<size_t>(index)];
    return true;
}

// デバイス名が一致するモニタを探す。つながっていなければ false。
// 開き直しで別のモニタの画面を送ってしまわないよう、index ではなく名前で探す
bool FindMonitorByName(const std::string& deviceName, MonitorEntry* entry, std::string* error) {
    std::vector<MonitorEntry> entries;
    if (!EnumMonitors(&entries, error)) {
        return false;
    }
    for (const MonitorEntry& candidate : entries) {
        if (candidate.info.deviceName == deviceName) {
            *entry = candidate;
            return true;
        }
    }
    *error = deviceName + " is not connected";
    return false;
}

// 今つながっているモニタの GDI のデバイス名（"\\.\DISPLAY1"）→ monitorDevicePath。
// デバイス名は再起動や抜き差しで変わるが、monitorDevicePath はモニタごとに変わらない。
// 複製表示で 1 つのデバイス名に複数のモニタがつながっていれば、最初のものを使う。
// 取れなかったモニタは入らない（呼び出し側がデバイス名にフォールバックする）
std::map<std::string, std::string> MonitorDevicePaths() {
    std::map<std::string, std::string> result;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    LONG status = ERROR_SUCCESS;
    do {
        UINT32 pathCount = 0;
        UINT32 modeCount = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) !=
            ERROR_SUCCESS) {
            return result;
        }
        paths.resize(pathCount);
        modes.resize(modeCount);
        status = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount,
                                    modes.data(), nullptr);
        if (status == ERROR_SUCCESS) {
            paths.resize(pathCount);
        }
    } while (status == ERROR_INSUFFICIENT_BUFFER);  // 問い合わせの間に構成が変わった
    if (status != ERROR_SUCCESS) {
        return result;
    }
    for (const DISPLAYCONFIG_PATH_INFO& path : paths) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source.header.size = sizeof(source);
        source.header.adapterId = path.sourceInfo.adapterId;
        source.header.id = path.sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS) {
            continue;
        }
        DISPLAYCONFIG_TARGET_DEVICE_NAME target{};
        target.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        target.header.size = sizeof(target);
        target.header.adapterId = path.targetInfo.adapterId;
        target.header.id = path.targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&target.header) != ERROR_SUCCESS ||
            target.monitorDevicePath[0] == L'\0') {
            continue;
        }
        result.emplace(Narrow(source.viewGdiDeviceName), Narrow(target.monitorDevicePath));
    }
    return result;
}

std::string HresultText(const winrt::hresult_error& e) {
    char code[16];
    std::snprintf(code, sizeof(code), "0x%08x", static_cast<uint32_t>(e.code().value));
    const std::string message = winrt::to_string(e.message());
    return message.empty() ? std::string(code) : std::string(code) + " " + message;
}

bool IsDeviceLost(HRESULT hr) {
    return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET;
}

const char* AccessStatusName(AccessStatus status) {
    switch (status) {
        case AccessStatus::DeniedBySystem:
            return "denied by system";
        case AccessStatus::NotDeclaredByApp:
            return "not declared by app";
        case AccessStatus::DeniedByUser:
            return "denied by user";
        case AccessStatus::UserPromptRequired:
            return "user prompt required";
        case AccessStatus::Allowed:
            return "allowed";
    }
    return "unknown";
}

// Direct3D11CaptureFrame.SystemRelativeTime（QPC を 100ns 単位にしたもの）を steady_clock に直す。
// steady_clock の起点に依存しないよう、今の QPC との差を今の steady_clock から引く
Clock::time_point SystemRelativeToSteady(winrt::Windows::Foundation::TimeSpan systemRelative,
                                         Clock::time_point now) {
    LARGE_INTEGER counter{};
    LARGE_INTEGER frequency{};
    QueryPerformanceCounter(&counter);
    QueryPerformanceFrequency(&frequency);
    const int64_t ticks = counter.QuadPart;
    const int64_t hz = frequency.QuadPart;
    // ticks * 10^7 はあふれうるので、秒と端数に分けて 100ns 単位にする
    const int64_t now100ns = (ticks / hz) * 10000000 + (ticks % hz) * 10000000 / hz;
    const std::chrono::duration<int64_t, std::ratio<1, 10000000>> age(now100ns -
                                                                       systemRelative.count());
    return now - std::chrono::duration_cast<Clock::duration>(age);
}

// フレームの変化領域を読む。取れない（未対応、ReportOnly 以外、数が多すぎる、空）なら false。
// 空を「変化なし」とは扱わない。フレームが届いた以上、どこかが変わっているはずなので全体を比べる
bool ReadDirtyRegions(const wgc::Direct3D11CaptureFrame& frame, std::vector<PixelRect>* rects) {
    rects->clear();
    const auto frame2 = frame.try_as<wgc::IDirect3D11CaptureFrame2>();
    if (frame2 == nullptr ||
        frame2.DirtyRegionMode() != wgc::GraphicsCaptureDirtyRegionMode::ReportOnly) {
        return false;
    }
    const auto regions = frame2.DirtyRegions();
    const uint32_t count = regions.Size();
    if (count == 0 || count > kMaxDirtyRects) {
        return false;
    }
    rects->reserve(count);
    for (const winrt::Windows::Graphics::RectInt32& region : regions) {
        PixelRect rect;
        rect.x = region.X;
        rect.y = region.Y;
        rect.width = region.Width;
        rect.height = region.Height;
        rects->push_back(rect);
    }
    return true;
}

// 同じ HRESULT を毎フレーム出し続けないよう、発生箇所ごとに 1 回だけ出す
enum LogSite {
    kSiteFrameArrived,
    kSiteReadback,
    kSiteBorder,
    kSiteCount,
};

class CaptureSource : public FrameSource {
public:
    ~CaptureSource() override;

    bool Open(int monitorIndex, bool captureCursor, bool useDirtyRegions,
              const CaptureLimits& limits, std::string* error);

    const std::vector<uint8_t>& Frame(int frameIndex) override;
    bool Updated() const override { return updated_; }
    bool DirtyRects(std::vector<PixelRect>* rects) const override;
    bool FrameDriven() const override { return true; }
    void WaitForFrame(Clock::time_point deadline) override;
    void Wake() override;
    bool LastFrameTiming(FrameTiming* timing) const override;
    SourceState State() const override;
    std::string StateReason() const override;
    bool TakeCaptureStats(CaptureStats* stats) override;

    // 動画モード（フェーズ5）。CPU への読み戻しをせず、GPU 上のテクスチャのまま返す
    void SetVideoMode(bool enabled) override;
    GpuDeviceHandle GpuDevice() const override {
        if (!d3dDevice_) {
            return {};
        }
        return {GpuBackend::kD3D11, d3dDevice_.get()};
    }
    uint64_t GpuDeviceGeneration() const override { return deviceGeneration_; }
    GpuFrameHandle GpuFrame() const override {
        // デバイスロストを検出してから RecoverDevice() で作り直すまでの間、および
        // 解像度不一致の古いテクスチャはエンコーダに渡さない
        if (!videoMode_ || deviceLost_.load() || !videoTexture_ ||
            videoTextureWidth_ != width_ || videoTextureHeight_ != height_) {
            return {};
        }
        return {GpuBackend::kD3D11, videoTexture_.get()};
    }

private:
    bool CreateDevice(std::string* error);
    bool CreateItem(const MonitorEntry& monitor, std::string* error);
    bool StartSession(std::string* error);
    // セッションとプールを閉じる。以降に届く古いセッションのフレームは世代番号で捨てる
    void StopSession();
    // 起動時と同じデバイス名のモニタを開き直す（D3D デバイスはそのまま）
    bool Reopen(std::string* error);
    // D3D デバイスを作り直してからセッションを張り直す。デバイスを作れなければ failed_
    void RecoverDevice();
    void ApplyBorderSetting();
    // フレームの間引きを止め（MinUpdateInterval）、変化領域の報告（DirtyRegionMode）を有効にする
    void ApplyLatencySettings();

    void OnFrameArrived(const wgc::Direct3D11CaptureFramePool& pool,
                        const wgd::Direct3D11::IDirect3DDevice& device, uint64_t generation);
    void OnItemClosed(uint64_t generation);

    // frame を buffer_ に読み戻す。使えないフレームなら false（buffer_ は前のまま）。
    // dirtyKnown なら dirty に重なるタイルだけを読み戻す（条件がそろわなければ画面全体）
    bool ReadBack(const wgc::Direct3D11CaptureFrame& frame, bool dirtyKnown,
                  const std::vector<PixelRect>& dirty);
    // 部分的に読み戻したまま kFullReadbackInterval たったら、控え（lastFrame_）から画面全体を
    // 読み戻す。読み戻したら true
    bool RefreshFromLastFrame();
    // 部分読み戻しの後、画面全体をまだ読み直していない（控えから読み直す必要がある）
    bool RefreshPending() const { return partialSinceFull_ && lastFrameValid_; }
    void EnsureStaging(int width, int height);
    // videoTexture_ を width x height（DEFAULT usage、BGRA8）で用意し直す。作り直した直後は
    // videoTexture_ が空なので、呼び出し側は必ずこの後にコピーを発行すること
    void EnsureVideoTexture(int width, int height);
    // frame の内容を CPU に読み戻さず、GPU 上で videoTexture_ にコピーする（動画モード用）。
    // 使えないフレームなら false（videoTexture_ は前のまま）
    bool CopyToVideoTexture(const wgc::Direct3D11CaptureFrame& frame);
    // 送れるサイズか。送れなければ理由を入れて false
    bool FitsLimits(int width, int height, std::string* reason) const;
    void LogOnce(LogSite site, const winrt::hresult_error& e, const char* what);

    int monitorIndex_ = 0;
    std::string deviceName_;  // 起動時に index から決まったデバイス名。開き直しはこの名前だけを探す
    bool captureCursor_ = true;
    bool useDirtyRegions_ = false;
    CaptureLimits limits_;

    winrt::com_ptr<ID3D11Device> d3dDevice_;
    winrt::com_ptr<ID3D11DeviceContext> context_;
    winrt::com_ptr<ID3D11Texture2D> staging_;
    int stagingWidth_ = 0;
    int stagingHeight_ = 0;
    // 最後に部分的に読み戻したフレームの控え（DEFAULT usage、staging と同じ大きさ）。
    // --dirty-regions のときだけ作る
    winrt::com_ptr<ID3D11Texture2D> lastFrame_;
    bool lastFrameValid_ = false;
    // 動画モード（SetVideoMode(true)）の間、キャプチャした画面を CPU に読み戻さず置いておく
    // GPU 上のテクスチャ（DEFAULT usage、BGRA8）。VideoEncoder::EncodeTexture にそのまま渡す
    bool videoMode_ = false;
    winrt::com_ptr<ID3D11Texture2D> videoTexture_;
    int videoTextureWidth_ = 0;
    int videoTextureHeight_ = 0;
    // GpuDevice() が返すデバイスを作り直す（CreateDevice を呼ぶ）たびに進む番号。呼び出し側が
    // VideoEncoder の作り直しが要るかを見分けるのに使う
    uint64_t deviceGeneration_ = 0;

    wgd::Direct3D11::IDirect3DDevice device_{nullptr};
    wgc::GraphicsCaptureItem item_{nullptr};
    wgc::Direct3D11CaptureFramePool framePool_{nullptr};
    wgc::GraphicsCaptureSession session_{nullptr};
    wgc::Direct3D11CaptureFramePool::FrameArrived_revoker frameArrivedRevoker_;
    wgc::GraphicsCaptureItem::Closed_revoker closedRevoker_;

    // latestMutex_ で守るもの。FrameArrived のスレッドとメインスレッドの両方が触る
    std::mutex latestMutex_;
    std::condition_variable frameCondition_;       // latest_ が置かれた・Wake された等を知らせる
    wgc::Direct3D11CaptureFrame latest_{nullptr};  // FrameArrived が置き、Frame が取る
    FrameTiming latestTiming_;                     // latest_ の時刻
    // latest_ までの変化領域。取られずに捨てたフレームのぶんも足し合わせてある。
    // latestDirtyKnown_ が false なら不明（画面全体を読み戻す）
    std::vector<PixelRect> latestDirty_;
    bool latestDirtyKnown_ = false;
    // FrameArrived が例外でフレームを落とした。次に置くフレームの変化領域は不明にする
    bool dirtyLost_ = false;
    bool wakeRequested_ = false;
    uint64_t sessionGeneration_ = 0;               // StopSession のたびに進める
    winrt::Windows::Graphics::SizeInt32 poolSize_{};  // フレームプールのバッファサイズ

    std::atomic<size_t> arrivedFrames_{0};
    std::atomic<bool> monitorClosed_{false};
    std::atomic<bool> deviceLost_{false};
    std::atomic<int> handlersRunning_{0};
    std::atomic<bool> dirtyRegionsEnabled_{false};  // DirtyRegionMode を設定できたか

    std::mutex logMutex_;
    std::set<uint32_t> loggedCodes_[kSiteCount];

    // ここから下はメインスレッドだけが触る
    std::vector<uint8_t> buffer_;
    bool updated_ = false;
    FrameTiming timing_;  // updated_ のときの、読み戻したフレームの時刻
    bool timingValid_ = false;  // 控えからの読み直しでは時刻を出さない
    // updated_ のとき、読み戻した範囲（タイル単位の横長の矩形）。dirtyKnown_ が false なら画面全体
    std::vector<PixelRect> dirtyRects_;
    bool dirtyKnown_ = false;
    std::vector<uint8_t> dirtyMarks_;  // 読み戻すタイルの印（作業用）
    // 次の読み戻しは画面全体にする（セッションの張り直し、staging の作り直し直後）
    bool needFullReadback_ = true;
    Clock::time_point lastFullReadback_{};
    bool partialSinceFull_ = false;  // 最後に画面全体を読んだ後に、部分的に読み戻した
    // D3D デバイスを失ったとき、次に作り直しを試してよい時刻
    Clock::time_point nextRecover_{};
    bool latencyReported_ = false;
    bool waitingReopen_ = false;
    Clock::time_point nextReopen_{};
    std::string closedReason_;
    std::string lastReopenError_;
    std::string sizeReason_;  // 空でなければ画面サイズが上限を超えている
    bool failed_ = false;
    std::string failReason_;
    bool borderChecked_ = false;
    bool borderAllowed_ = false;
    bool borderReported_ = false;

    size_t statReadbacks_ = 0;
    double statReadbackMs_ = 0.0;
    double statReadbackMaxMs_ = 0.0;
    size_t statFullReadbacks_ = 0;
};

CaptureSource::~CaptureSource() {
    // ハンドラを外してセッションとプールを閉じる（順序の理由は StopSession）
    StopSession();
    // revoke は実行中のハンドラの完了を待たない。ハンドラは this に触るので、抜けるまで待つ。
    // 呼び出しが始まってからカウンタを増やすまでの一瞬は拾えないが、プールを閉じた後なので
    // 新しい呼び出しはもう来ない
    while (handlersRunning_.load() > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

bool CaptureSource::Open(int monitorIndex, bool captureCursor, bool useDirtyRegions,
                         const CaptureLimits& limits, std::string* error) {
    monitorIndex_ = monitorIndex;
    captureCursor_ = captureCursor;
    useDirtyRegions_ = useDirtyRegions;
    limits_ = limits;
    try {
        if (!wgc::GraphicsCaptureSession::IsSupported()) {
            *error = "Windows.Graphics.Capture is not supported on this system";
            return false;
        }
    } catch (const winrt::hresult_error& e) {
        *error = "Windows.Graphics.Capture is not available: " + HresultText(e);
        return false;
    }

    MonitorEntry monitor;
    if (!FindMonitor(monitorIndex_, &monitor, error)) {
        return false;
    }
    deviceName_ = monitor.info.deviceName;
    if (!CreateDevice(error) || !CreateItem(monitor, error)) {
        return false;
    }

    const winrt::Windows::Graphics::SizeInt32 size = item_.Size();
    std::string reason;
    if (!FitsLimits(size.Width, size.Height, &reason)) {
        *error = reason;
        return false;
    }
    width_ = size.Width;
    height_ = size.Height;
    // 最初のフレームが来なかったときは黒い画面を送る
    buffer_.assign(static_cast<size_t>(width_) * static_cast<size_t>(height_) * 4, 0);

    if (!StartSession(error)) {
        return false;
    }

    // 接続直後のキーフレームが黒い画面にならないよう、最初のフレームを待っておく
    const Clock::time_point deadline = Clock::now() + kFirstFrameTimeout;
    while (Clock::now() < deadline) {
        Frame(0);
        if (failed_) {
            *error = failReason_;
            return false;
        }
        if (updated_) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::printf("capture: no frame within %lld ms; starting with a black screen\n",
                static_cast<long long>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(kFirstFrameTimeout)
                        .count()));
    return true;
}

bool CaptureSource::CreateDevice(std::string* error) {
    // BGRA_SUPPORT は WGC との相互運用に必要。ハードウェアで作れなければ WARP に落とす
    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    HRESULT hr = E_FAIL;
    for (const D3D_DRIVER_TYPE driver : {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP}) {
        d3dDevice_ = nullptr;
        context_ = nullptr;
        hr = D3D11CreateDevice(nullptr, driver, nullptr, flags, nullptr, 0, D3D11_SDK_VERSION,
                               d3dDevice_.put(), nullptr, context_.put());
        if (SUCCEEDED(hr)) {
            if (driver == D3D_DRIVER_TYPE_WARP) {
                std::printf("capture: no hardware D3D11 device; using WARP\n");
            }
            break;
        }
    }
    if (FAILED(hr)) {
        char message[64];
        std::snprintf(message, sizeof(message), "D3D11CreateDevice failed: 0x%08x",
                      static_cast<uint32_t>(hr));
        *error = message;
        return false;
    }
    staging_ = nullptr;
    stagingWidth_ = 0;
    stagingHeight_ = 0;
    lastFrame_ = nullptr;
    lastFrameValid_ = false;
    videoTexture_ = nullptr;
    videoTextureWidth_ = 0;
    videoTextureHeight_ = 0;
    // 新しいデバイスになった。呼び出し側（RunSession）はこれで VideoEncoder を作り直す
    ++deviceGeneration_;

    try {
        const winrt::com_ptr<IDXGIDevice> dxgiDevice = d3dDevice_.as<IDXGIDevice>();
        winrt::com_ptr<::IInspectable> inspectable;
        winrt::check_hresult(
            CreateDirect3D11DeviceFromDXGIDevice(dxgiDevice.get(), inspectable.put()));
        device_ = inspectable.as<wgd::Direct3D11::IDirect3DDevice>();
    } catch (const winrt::hresult_error& e) {
        *error = "cannot wrap the D3D11 device for capture: " + HresultText(e);
        return false;
    }
    return true;
}

bool CaptureSource::CreateItem(const MonitorEntry& monitor, std::string* error) {
    try {
        const auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem,
                                                           IGraphicsCaptureItemInterop>();
        const winrt::guid itemGuid = winrt::guid_of<wgc::IGraphicsCaptureItem>();
        wgc::GraphicsCaptureItem item{nullptr};
        winrt::check_hresult(interop->CreateForMonitor(
            monitor.handle, reinterpret_cast<const GUID&>(itemGuid), winrt::put_abi(item)));
        item_ = item;
    } catch (const winrt::hresult_error& e) {
        *error = "cannot capture " + monitor.info.deviceName + ": " + HresultText(e);
        return false;
    }
    return true;
}

bool CaptureSource::StartSession(std::string* error) {
    try {
        const winrt::Windows::Graphics::SizeInt32 size = item_.Size();
        uint64_t generation = 0;
        {
            std::lock_guard<std::mutex> lock(latestMutex_);
            generation = sessionGeneration_;
            poolSize_ = size;
        }

        // FreeThreaded にすると FrameArrived は DispatcherQueue なしでワーカースレッドに来る
        framePool_ = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
            device_, wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized, kPoolBuffers, size);
        // ハンドラにはこのセッションのデバイスと世代を値で渡す。メインスレッドが device_ を
        // 作り直している最中に、古いセッションのハンドラが device_ を読むことがないように
        const wgd::Direct3D11::IDirect3DDevice device = device_;
        frameArrivedRevoker_ = framePool_.FrameArrived(
            winrt::auto_revoke,
            [this, device, generation](const wgc::Direct3D11CaptureFramePool& pool,
                                       const winrt::Windows::Foundation::IInspectable&) {
                OnFrameArrived(pool, device, generation);
            });
        closedRevoker_ = item_.Closed(
            winrt::auto_revoke, [this, generation](const wgc::GraphicsCaptureItem&,
                                                   const winrt::Windows::Foundation::IInspectable&) {
                OnItemClosed(generation);
            });

        session_ = framePool_.CreateCaptureSession(item_);
        session_.IsCursorCaptureEnabled(captureCursor_);
        ApplyBorderSetting();
        ApplyLatencySettings();
        // 新しいセッションの最初のフレームは、変化領域の起点がないので画面全体を読む
        needFullReadback_ = true;
        partialSinceFull_ = false;
        session_.StartCapture();
    } catch (const winrt::hresult_error& e) {
        if (IsDeviceLost(e.code().value)) {
            deviceLost_.store(true);
        }
        *error = "capture session setup failed: " + HresultText(e);
        return false;
    }
    return true;
}

void CaptureSource::ApplyBorderSetting() {
    // 黄色い枠は常に消す（ユーザー決定）。許可の確認はプロセスで 1 回だけ
    if (!borderChecked_) {
        borderChecked_ = true;
        try {
            const AccessStatus status =
                wgc::GraphicsCaptureAccess::RequestAccessAsync(
                    wgc::GraphicsCaptureAccessKind::Borderless)
                    .get();
            if (status == AccessStatus::Allowed) {
                borderAllowed_ = true;
            } else {
                std::printf("capture: cannot disable the capture border (access %s); "
                            "the yellow border stays\n",
                            AccessStatusName(status));
            }
        } catch (const winrt::hresult_error& e) {
            // Windows 10 など、枠を消す API がない
            std::printf("capture: cannot disable the capture border (%s); the yellow border stays\n",
                        HresultText(e).c_str());
        }
    }
    if (!borderAllowed_) {
        return;
    }
    try {
        session_.IsBorderRequired(false);
        if (!borderReported_) {
            std::printf("capture: capture border disabled (no on-screen capture indicator)\n");
            borderReported_ = true;
        }
    } catch (const winrt::hresult_error& e) {
        LogOnce(kSiteBorder, e, "cannot disable the capture border; the yellow border stays");
    }
}

void CaptureSource::ApplyLatencySettings() {
    // どちらも Windows 11 24H2 以降の API。ない環境では例外になるので、ログだけ出して続ける。
    // ログはプロセスで 1 回（開き直しのたびに出さない）
    try {
        const winrt::Windows::Foundation::TimeSpan previous = session_.MinUpdateInterval();
        session_.MinUpdateInterval(kMinUpdateInterval);
        if (!latencyReported_) {
            std::printf("capture: MinUpdateInterval %.1f ms -> %.1f ms\n",
                        std::chrono::duration<double, std::milli>(previous).count(),
                        std::chrono::duration<double, std::milli>(session_.MinUpdateInterval())
                            .count());
        }
    } catch (const winrt::hresult_error& e) {
        if (!latencyReported_) {
            std::printf("capture: cannot set MinUpdateInterval (%s); frames may be throttled\n",
                        HresultText(e).c_str());
        }
    }
    if (!useDirtyRegions_) {
        latencyReported_ = true;
        return;
    }
    try {
        // ReportOnly はフレームの中身は画面全体のまま、変化領域だけを報告する
        session_.DirtyRegionMode(wgc::GraphicsCaptureDirtyRegionMode::ReportOnly);
        dirtyRegionsEnabled_.store(true);
        if (!latencyReported_) {
            std::printf("capture: dirty regions enabled; reading back changed tiles only "
                        "(changes outside them may stay stale for up to %lld s)\n",
                        static_cast<long long>(
                            std::chrono::duration_cast<std::chrono::seconds>(kFullReadbackInterval)
                                .count()));
        }
    } catch (const winrt::hresult_error& e) {
        dirtyRegionsEnabled_.store(false);
        if (!latencyReported_) {
            std::printf("capture: dirty regions are not available (%s); comparing full frames\n",
                        HresultText(e).c_str());
        }
    }
    latencyReported_ = true;
}

void CaptureSource::StopSession() {
    {
        std::lock_guard<std::mutex> lock(latestMutex_);
        ++sessionGeneration_;
        if (latest_ != nullptr) {
            latest_.Close();
            latest_ = nullptr;
        }
    }
    // ハンドラを外してからセッションとプールを閉じる。逆順（Close の後に revoke）にすると、
    // FreeThreaded のプールでは revoke（remove_FrameArrived）の中でプロセスが落ちる（実測）。
    // revoke は実行中・発火済みのハンドラの完了を待たないが、それらは世代が古いので何もしない
    frameArrivedRevoker_.revoke();
    closedRevoker_.revoke();
    try {
        if (session_ != nullptr) {
            session_.Close();
        }
        if (framePool_ != nullptr) {
            framePool_.Close();
        }
    } catch (const winrt::hresult_error&) {
        // 閉じる途中の失敗は、どのみち作り直すので無視する
    }
    session_ = nullptr;
    framePool_ = nullptr;
}

bool CaptureSource::Reopen(std::string* error) {
    StopSession();
    item_ = nullptr;
    MonitorEntry monitor;
    if (!FindMonitorByName(deviceName_, &monitor, error) || !CreateItem(monitor, error)) {
        return false;
    }
    // 開き直したモニタのサイズが上限を超えていれば、その理由で送信を止めたままにする。
    // セッションは張っておき、解像度が戻ってフレームが届けば再開する
    const winrt::Windows::Graphics::SizeInt32 size = item_.Size();
    std::string reason;
    if (FitsLimits(size.Width, size.Height, &reason)) {
        sizeReason_.clear();
    } else {
        sizeReason_ = reason;
    }
    return StartSession(error);
}

void CaptureSource::RecoverDevice() {
    HRESULT reason = S_OK;
    if (d3dDevice_ != nullptr) {
        reason = d3dDevice_->GetDeviceRemovedReason();
    }
    std::printf("capture: D3D device lost (0x%08x); recreating the device and the session\n",
                static_cast<uint32_t>(reason));
    std::fflush(stdout);

    StopSession();
    item_ = nullptr;
    device_ = nullptr;
    staging_ = nullptr;
    lastFrame_ = nullptr;
    lastFrameValid_ = false;
    videoTexture_ = nullptr;
    videoTextureWidth_ = 0;
    videoTextureHeight_ = 0;
    context_ = nullptr;
    d3dDevice_ = nullptr;

    std::string error;
    bool created = false;
    for (int attempt = 0; attempt < kDeviceRecreateAttempts; ++attempt) {
        if (attempt > 0) {
            std::this_thread::sleep_for(kDeviceRecreateDelay);
        }
        if (CreateDevice(&error)) {
            created = true;
            break;
        }
    }
    if (!created) {
        failed_ = true;
        failReason_ = "capture is unrecoverable: cannot recreate the D3D device (" + error + ")";
        return;
    }

    deviceLost_.store(false);
    if (Reopen(&error)) {
        waitingReopen_ = false;
        std::printf("capture: recovered from the lost D3D device\n");
    } else {
        // デバイスは戻ったがモニタを開けない。モニタが外れたときと同じく開き直しを続ける
        waitingReopen_ = true;
        nextReopen_ = Clock::now() + kReopenInterval;
        closedReason_ = "monitor " + std::to_string(monitorIndex_) + " (" + deviceName_ +
                        ") cannot be reopened after the device loss; waiting for it";
        lastReopenError_ = error;
        std::printf("capture: %s\n", error.c_str());
    }
    std::fflush(stdout);
}

void CaptureSource::OnFrameArrived(const wgc::Direct3D11CaptureFramePool& pool,
                                   const wgd::Direct3D11::IDirect3DDevice& device,
                                   uint64_t generation) {
    handlersRunning_.fetch_add(1);
    try {
        wgc::Direct3D11CaptureFrame frame = pool.TryGetNextFrame();
        if (frame != nullptr) {
            FrameTiming timing;
            timing.arrived = Clock::now();
            timing.captured = SystemRelativeToSteady(frame.SystemRelativeTime(), timing.arrived);
            const winrt::Windows::Graphics::SizeInt32 contentSize = frame.ContentSize();
            std::vector<PixelRect> dirty;
            const bool dirtyKnown = dirtyRegionsEnabled_.load() && ReadDirtyRegions(frame, &dirty);
            bool resized = false;
            bool delivered = false;
            {
                std::lock_guard<std::mutex> lock(latestMutex_);
                if (generation != sessionGeneration_) {
                    // 閉じたセッションの残り。使わない
                    frame.Close();
                    frame = nullptr;
                } else {
                    arrivedFrames_.fetch_add(1);
                    resized = contentSize.Width != poolSize_.Width ||
                              contentSize.Height != poolSize_.Height;
                    // 取られていない古いフレームは閉じてプールに返す。手元には常に最新 1 枚だけ。
                    // 変化領域は捨てたフレームのぶんも足し合わせる（どれか 1 枚でも不明なら不明）
                    const bool pending = latest_ != nullptr;
                    if (pending) {
                        latest_.Close();
                    }
                    if (!pending) {
                        latestDirty_.swap(dirty);
                        latestDirtyKnown_ = dirtyKnown;
                    } else if (latestDirtyKnown_ && dirtyKnown &&
                               latestDirty_.size() + dirty.size() <= kMaxDirtyRects) {
                        latestDirty_.insert(latestDirty_.end(), dirty.begin(), dirty.end());
                    } else {
                        latestDirty_.clear();
                        latestDirtyKnown_ = false;
                    }
                    if (resized || dirtyLost_) {
                        latestDirty_.clear();
                        latestDirtyKnown_ = false;
                        dirtyLost_ = false;
                    }
                    latest_ = frame;
                    latestTiming_ = timing;
                    delivered = true;
                }
            }
            if (delivered) {
                frameCondition_.notify_one();
            }

            if (resized && contentSize.Width > 0 && contentSize.Height > 0) {
                // 解像度が変わった。以降のフレームを新しいサイズで受けるようプールを作り直す。
                // このフレーム自体は古いサイズのテクスチャに載っている（縮小なら全体が収まっている）。
                // poolSize_ は作り直せたときだけ進める。失敗したら次のフレームでまた試す
                pool.Recreate(device, wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized,
                              kPoolBuffers, contentSize);
                std::lock_guard<std::mutex> lock(latestMutex_);
                if (generation == sessionGeneration_) {
                    poolSize_ = contentSize;
                }
            }
        }
    } catch (const winrt::hresult_error& e) {
        if (IsDeviceLost(e.code().value)) {
            // 復帰はメインスレッドで行うので起こす。WaitForFrame が条件を見てから眠るまでの間に
            // 立てて起こし損ねないよう、latestMutex_ の中で立てる
            {
                std::lock_guard<std::mutex> lock(latestMutex_);
                deviceLost_.store(true);
            }
            frameCondition_.notify_one();
        } else {
            LogOnce(kSiteFrameArrived, e, "frame handling failed");
        }
        // フレームを落とした（か、落としたか分からない）。その変化領域は失われたので、
        // 次に置くフレームは画面全体を読み戻させる
        std::lock_guard<std::mutex> lock(latestMutex_);
        dirtyLost_ = true;
    }
    handlersRunning_.fetch_sub(1);
}

void CaptureSource::OnItemClosed(uint64_t generation) {
    handlersRunning_.fetch_add(1);
    {
        std::lock_guard<std::mutex> lock(latestMutex_);
        if (generation == sessionGeneration_) {
            // モニタが外れた・スリープで消えた等。後始末と開き直しはメインスレッドで行う
            monitorClosed_.store(true);
        }
    }
    frameCondition_.notify_one();
    handlersRunning_.fetch_sub(1);
}

void CaptureSource::WaitForFrame(Clock::time_point deadline) {
    if (failed_) {
        return;
    }
    // モニタの開き直しを待っている間は、次に試す時刻でも起きる
    if (waitingReopen_ && nextReopen_ < deadline) {
        deadline = nextReopen_;
    }
    // 部分的に読み戻したまま画面が止まったら、控えから画面全体を読み直す時刻に起きる
    if (RefreshPending() && lastFullReadback_ + kFullReadbackInterval < deadline) {
        deadline = lastFullReadback_ + kFullReadbackInterval;
    }
    // デバイスを失っていても、次に作り直しを試す時刻までは起きない
    if (deviceLost_.load() && nextRecover_ < deadline) {
        deadline = std::max(nextRecover_, Clock::now());
    }
    std::unique_lock<std::mutex> lock(latestMutex_);
    frameCondition_.wait_until(lock, deadline, [this] {
        return latest_ != nullptr || wakeRequested_ || monitorClosed_.load() ||
               (deviceLost_.load() && Clock::now() >= nextRecover_);
    });
    wakeRequested_ = false;
}

void CaptureSource::Wake() {
    {
        std::lock_guard<std::mutex> lock(latestMutex_);
        wakeRequested_ = true;
    }
    frameCondition_.notify_one();
}

const std::vector<uint8_t>& CaptureSource::Frame(int frameIndex) {
    (void)frameIndex;  // 番号ではなく、その時点で最新の画面を返す
    updated_ = false;
    if (failed_) {
        return buffer_;
    }

    if (deviceLost_.load()) {
        // 作り直した直後にまた失ったときに空回りしないよう、間隔を空けて試す
        const Clock::time_point now = Clock::now();
        if (now < nextRecover_) {
            return buffer_;
        }
        nextRecover_ = now + kDeviceRecreateDelay;
        RecoverDevice();
        if (failed_) {
            return buffer_;
        }
    }

    if (monitorClosed_.exchange(false)) {
        StopSession();
        item_ = nullptr;
        waitingReopen_ = true;
        nextReopen_ = Clock::now() + kReopenInterval;
        closedReason_ = "monitor " + std::to_string(monitorIndex_) + " (" + deviceName_ +
                        ") is no longer available; waiting for the same monitor to return";
        lastReopenError_.clear();
        return buffer_;
    }

    if (waitingReopen_) {
        const Clock::time_point now = Clock::now();
        if (now < nextReopen_) {
            return buffer_;
        }
        std::string error;
        if (!Reopen(&error)) {
            nextReopen_ = now + kReopenInterval;
            // 2 秒ごとに同じ失敗を出し続けない
            if (error != lastReopenError_) {
                std::printf("capture: reopen failed: %s\n", error.c_str());
                std::fflush(stdout);
                lastReopenError_ = error;
            }
            return buffer_;
        }
        waitingReopen_ = false;
        lastReopenError_.clear();
        std::printf("capture: reopened monitor %d (%s)\n", monitorIndex_, deviceName_.c_str());
        std::fflush(stdout);
    }

    wgc::Direct3D11CaptureFrame frame{nullptr};
    FrameTiming timing;
    std::vector<PixelRect> dirty;
    bool dirtyKnown = false;
    {
        std::lock_guard<std::mutex> lock(latestMutex_);
        frame = std::move(latest_);
        latest_ = nullptr;
        timing = latestTiming_;
        dirty.swap(latestDirty_);
        dirtyKnown = latestDirtyKnown_;
        latestDirty_.clear();
        latestDirtyKnown_ = false;
    }
    if (frame == nullptr) {
        // WGC は画面が変わったときしかフレームをくれない。前回の内容をそのまま返す。
        // ただし変化領域だけを読んだまま画面が止まったら、控えから画面全体を読み直す
        // （動画モード中は変化領域・控えを使わないので何もしない）
        if (!videoMode_ && RefreshPending() &&
            Clock::now() - lastFullReadback_ >= kFullReadbackInterval) {
            try {
                updated_ = RefreshFromLastFrame();
            } catch (const winrt::hresult_error& e) {
                updated_ = false;
                if (IsDeviceLost(e.code().value)) {
                    deviceLost_.store(true);
                } else {
                    LogOnce(kSiteReadback, e, "readback failed");
                    lastFrameValid_ = false;  // 同じ失敗を繰り返さない。次のフレームで全体を読む
                    needFullReadback_ = true;
                }
            }
            timingValid_ = false;
        }
        return buffer_;
    }

    try {
        // 動画モード中は CPU に読み戻さず、GPU 上でエンコーダ用テクスチャにコピーするだけ
        updated_ = videoMode_ ? CopyToVideoTexture(frame) : ReadBack(frame, dirtyKnown, dirty);
        timing_ = timing;
        timingValid_ = true;
        frame.Close();
    } catch (const winrt::hresult_error& e) {
        updated_ = false;
        if (IsDeviceLost(e.code().value)) {
            // 作り直しは次の Frame で、nextRecover_ の間隔を守って行う
            frame = nullptr;
            deviceLost_.store(true);
        } else {
            LogOnce(kSiteReadback, e, "readback failed");
        }
    }
    if (!updated_ && !videoMode_) {
        // 受け取ったフレームを読み戻せなかった。その変化領域は失われたので、次は画面全体を読む
        needFullReadback_ = true;
    }
    return buffer_;
}

SourceState CaptureSource::State() const {
    if (failed_) {
        return SourceState::kFailed;
    }
    if (waitingReopen_ || !sizeReason_.empty()) {
        return SourceState::kUnavailable;
    }
    return SourceState::kReady;
}

std::string CaptureSource::StateReason() const {
    if (failed_) {
        return failReason_;
    }
    if (waitingReopen_) {
        return closedReason_;
    }
    return sizeReason_;
}

bool CaptureSource::FitsLimits(int width, int height, std::string* reason) const {
    char message[160];
    if (width < 1 || height < 1) {
        std::snprintf(message, sizeof(message), "screen size %dx%d is empty", width, height);
    } else if (width > limits_.maxDimension || height > limits_.maxDimension) {
        std::snprintf(message, sizeof(message),
                      "screen size %dx%d exceeds the Quest limit of %d px per side", width, height,
                      limits_.maxDimension);
    } else if (static_cast<int64_t>(width) * height > limits_.maxPixels) {
        std::snprintf(message, sizeof(message),
                      "screen size %dx%d exceeds the Quest limit of %lld pixels", width, height,
                      static_cast<long long>(limits_.maxPixels));
    } else {
        return true;
    }
    *reason = message;
    return false;
}

void CaptureSource::LogOnce(LogSite site, const winrt::hresult_error& e, const char* what) {
    const uint32_t code = static_cast<uint32_t>(e.code().value);
    {
        std::lock_guard<std::mutex> lock(logMutex_);
        if (!loggedCodes_[site].insert(code).second) {
            return;
        }
    }
    std::printf("capture: %s (%s); further 0x%08x errors here are not logged\n", what,
                HresultText(e).c_str(), code);
    std::fflush(stdout);
}

bool CaptureSource::ReadBack(const wgc::Direct3D11CaptureFrame& frame, bool dirtyKnown,
                             const std::vector<PixelRect>& dirty) {
    const winrt::Windows::Graphics::SizeInt32 size = frame.ContentSize();
    std::string reason;
    if (!FitsLimits(size.Width, size.Height, &reason)) {
        // 送れないサイズ。読み戻さず、前の画面を持ったまま送信を止める（範囲に戻れば再開する）
        sizeReason_ = reason;
        return false;
    }
    sizeReason_.clear();

    winrt::com_ptr<ID3D11Texture2D> texture;
    const auto access = frame.Surface().as<DxgiInterfaceAccess>();
    winrt::check_hresult(access->GetInterface(winrt::guid_of<ID3D11Texture2D>(), texture.put_void()));

    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    if (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
        return false;
    }
    if (desc.Width < static_cast<UINT>(size.Width) || desc.Height < static_cast<UINT>(size.Height)) {
        // 解像度が上がった直後の 1 枚は古い（小さい）テクスチャに切り詰められている。
        // プールは作り直したので、次のフレームから正しいサイズで来る
        return false;
    }

    EnsureStaging(size.Width, size.Height);

    const Clock::time_point start = Clock::now();
    const bool sameSize = desc.Width == static_cast<UINT>(size.Width) &&
                          desc.Height == static_cast<UINT>(size.Height);
    // 変化領域だけを読めるのは、buffer_ が同じ大きさの前の画面を丸ごと持っているときだけ
    const bool partial =
        dirtyKnown && !needFullReadback_ && sameSize && size.Width == width_ &&
        size.Height == height_ &&
        buffer_.size() == static_cast<size_t>(width_) * static_cast<size_t>(height_) * 4 &&
        start - lastFullReadback_ < kFullReadbackInterval;
    std::vector<PixelRect> runs;
    if (partial) {
        // 変化領域に重なるタイルを、タイル行ごとの横長の矩形にまとめて読む。
        // 画面外だけの変化で読む範囲が空なら、下の画面全体の読み戻しに回す
        const TileGrid grid = MakeTileGrid(size.Width, size.Height);
        MarkTilesInRects(grid, dirty, &dirtyMarks_);
        MarkedTileRuns(grid, dirtyMarks_, &runs);
    }
    if (!runs.empty()) {
        // 画面が止まったときにここから画面全体を読み直せるよう、フレームを控えておく（GPU 内のコピー）。
        // staging へのコピーより先に出すので、下の Map が終わった時点で控えのコピーも終わっており、
        // フレームをプールに返した後で WGC に上書きされる心配がない
        if (lastFrame_ != nullptr) {
            context_->CopyResource(lastFrame_.get(), texture.get());
            lastFrameValid_ = true;
        }
        for (const PixelRect& run : runs) {
            D3D11_BOX box{};
            box.left = static_cast<UINT>(run.x);
            box.top = static_cast<UINT>(run.y);
            box.right = static_cast<UINT>(run.x + run.width);
            box.bottom = static_cast<UINT>(run.y + run.height);
            box.back = 1;
            context_->CopySubresourceRegion(staging_.get(), 0, box.left, box.top, 0,
                                            texture.get(), 0, &box);
        }
        // staging の変化領域外は古いままだが、そこは読まない
        D3D11_MAPPED_SUBRESOURCE mapped{};
        winrt::check_hresult(context_->Map(staging_.get(), 0, D3D11_MAP_READ, 0, &mapped));
        if (mapped.RowPitch < static_cast<UINT>(size.Width) * 4) {
            // 行が途中で切れる。1 矩形も写さず、buffer_ は前の画面のまま次は全体を読む
            context_->Unmap(staging_.get(), 0);
            needFullReadback_ = true;
            return false;
        }
        bool copied = true;
        for (const PixelRect& run : runs) {
            copied = CopyBgraRect(static_cast<const uint8_t*>(mapped.pData), mapped.RowPitch,
                                  size.Width, size.Height, run, &buffer_) &&
                     copied;
        }
        context_->Unmap(staging_.get(), 0);
        if (!copied) {
            // 矩形は MarkedTileRuns が画面内に作るので起きないはずだが、一部しか写せていなければ
            // 次は全体を読む
            needFullReadback_ = true;
            return false;
        }
        dirtyRects_.swap(runs);
        dirtyKnown_ = true;
        partialSinceFull_ = true;
        const double elapsedMs =
            std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        ++statReadbacks_;
        statReadbackMs_ += elapsedMs;
        statReadbackMaxMs_ = std::max(statReadbackMaxMs_, elapsedMs);
        return true;
    }

    if (sameSize) {
        context_->CopyResource(staging_.get(), texture.get());
    } else {
        // 解像度が下がった直後は、大きいテクスチャの左上に新しい画面が載っている
        D3D11_BOX box{};
        box.right = static_cast<UINT>(size.Width);
        box.bottom = static_cast<UINT>(size.Height);
        box.back = 1;
        context_->CopySubresourceRegion(staging_.get(), 0, 0, 0, 0, texture.get(), 0, &box);
    }

    // Map は GPU のコピー完了を待つ。1920x1080 で数 ms 以内なので同期で読む。
    // デバイスを失っているとここで DXGI_ERROR_DEVICE_REMOVED が返る（Frame で作り直す）
    D3D11_MAPPED_SUBRESOURCE mapped{};
    winrt::check_hresult(context_->Map(staging_.get(), 0, D3D11_MAP_READ, 0, &mapped));
    const bool packed = PackBgraRows(static_cast<const uint8_t*>(mapped.pData), mapped.RowPitch,
                                     size.Width, size.Height, &buffer_);
    context_->Unmap(staging_.get(), 0);
    if (!packed) {
        // RowPitch が行より短いことはないはずだが、そのときは buffer_ に触らず前の画面を送り続ける
        return false;
    }

    const double elapsedMs =
        std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    ++statReadbacks_;
    ++statFullReadbacks_;
    statReadbackMs_ += elapsedMs;
    statReadbackMaxMs_ = std::max(statReadbackMaxMs_, elapsedMs);

    width_ = size.Width;
    height_ = size.Height;
    dirtyKnown_ = false;
    dirtyRects_.clear();
    needFullReadback_ = false;
    partialSinceFull_ = false;
    lastFullReadback_ = start;
    return true;
}

bool CaptureSource::RefreshFromLastFrame() {
    // 控えは staging と同じ大きさで、buffer_ もその大きさのときだけ使える
    if (staging_ == nullptr || lastFrame_ == nullptr || stagingWidth_ != width_ ||
        stagingHeight_ != height_) {
        lastFrameValid_ = false;
        needFullReadback_ = true;
        return false;
    }
    const Clock::time_point start = Clock::now();
    context_->CopyResource(staging_.get(), lastFrame_.get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    winrt::check_hresult(context_->Map(staging_.get(), 0, D3D11_MAP_READ, 0, &mapped));
    const bool packed = PackBgraRows(static_cast<const uint8_t*>(mapped.pData), mapped.RowPitch,
                                     width_, height_, &buffer_);
    context_->Unmap(staging_.get(), 0);
    if (!packed) {
        lastFrameValid_ = false;
        needFullReadback_ = true;
        return false;
    }

    const double elapsedMs =
        std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    ++statReadbacks_;
    ++statFullReadbacks_;
    statReadbackMs_ += elapsedMs;
    statReadbackMaxMs_ = std::max(statReadbackMaxMs_, elapsedMs);

    dirtyKnown_ = false;
    dirtyRects_.clear();
    partialSinceFull_ = false;
    lastFullReadback_ = start;
    return true;
}

bool CaptureSource::DirtyRects(std::vector<PixelRect>* rects) const {
    if (!updated_ || !dirtyKnown_) {
        return false;
    }
    *rects = dirtyRects_;
    return true;
}

void CaptureSource::EnsureStaging(int width, int height) {
    if (staging_ != nullptr && stagingWidth_ == width && stagingHeight_ == height) {
        return;
    }
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(width);
    desc.Height = static_cast<UINT>(height);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    staging_ = nullptr;
    lastFrame_ = nullptr;
    lastFrameValid_ = false;
    winrt::check_hresult(d3dDevice_->CreateTexture2D(&desc, nullptr, staging_.put()));
    if (useDirtyRegions_) {
        // 控えは GPU 上に置くだけなので DEFAULT usage（CPU からは読まない）
        D3D11_TEXTURE2D_DESC copyDesc = desc;
        copyDesc.Usage = D3D11_USAGE_DEFAULT;
        copyDesc.CPUAccessFlags = 0;
        winrt::check_hresult(d3dDevice_->CreateTexture2D(&copyDesc, nullptr, lastFrame_.put()));
    }
    stagingWidth_ = width;
    stagingHeight_ = height;
    // 作り直した staging は空なので、次は画面全体を読む
    needFullReadback_ = true;
}

void CaptureSource::EnsureVideoTexture(int width, int height) {
    if (videoTexture_ != nullptr && videoTextureWidth_ == width && videoTextureHeight_ == height) {
        return;
    }
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(width);
    desc.Height = static_cast<UINT>(height);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    videoTexture_ = nullptr;
    winrt::check_hresult(d3dDevice_->CreateTexture2D(&desc, nullptr, videoTexture_.put()));
    videoTextureWidth_ = width;
    videoTextureHeight_ = height;
}

bool CaptureSource::CopyToVideoTexture(const wgc::Direct3D11CaptureFrame& frame) {
    const winrt::Windows::Graphics::SizeInt32 size = frame.ContentSize();
    std::string reason;
    if (!FitsLimits(size.Width, size.Height, &reason)) {
        // 送れないサイズ。コピーせず、前のテクスチャを持ったまま送信を止める（範囲に戻れば再開する）
        sizeReason_ = reason;
        return false;
    }
    sizeReason_.clear();

    winrt::com_ptr<ID3D11Texture2D> texture;
    const auto access = frame.Surface().as<DxgiInterfaceAccess>();
    winrt::check_hresult(access->GetInterface(winrt::guid_of<ID3D11Texture2D>(), texture.put_void()));

    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    if (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
        return false;
    }
    if (desc.Width < static_cast<UINT>(size.Width) || desc.Height < static_cast<UINT>(size.Height)) {
        // 解像度が上がった直後の 1 枚は古い（小さい）テクスチャに切り詰められている
        return false;
    }

    EnsureVideoTexture(size.Width, size.Height);

    // 動画モードは差分を取らないので、常に画面全体を GPU 上でコピーする
    // （CPU 読み戻しの ReadBack と違い、変化領域は使わない）
    if (desc.Width == static_cast<UINT>(size.Width) && desc.Height == static_cast<UINT>(size.Height)) {
        context_->CopyResource(videoTexture_.get(), texture.get());
    } else {
        // 解像度が下がった直後は、大きいテクスチャの左上に新しい画面が載っている
        D3D11_BOX box{};
        box.right = static_cast<UINT>(size.Width);
        box.bottom = static_cast<UINT>(size.Height);
        box.back = 1;
        context_->CopySubresourceRegion(videoTexture_.get(), 0, 0, 0, 0, texture.get(), 0, &box);
    }

    width_ = size.Width;
    height_ = size.Height;
    dirtyKnown_ = false;
    dirtyRects_.clear();
    return true;
}

bool CaptureSource::LastFrameTiming(FrameTiming* timing) const {
    if (!updated_ || !timingValid_) {
        return false;
    }
    *timing = timing_;
    return true;
}

bool CaptureSource::TakeCaptureStats(CaptureStats* stats) {
    stats->arrivedFrames = arrivedFrames_.exchange(0);
    stats->readbacks = statReadbacks_;
    stats->readbackMs = statReadbackMs_;
    stats->readbackMaxMs = statReadbackMaxMs_;
    stats->fullReadbacks = statFullReadbacks_;
    statReadbacks_ = 0;
    statReadbackMs_ = 0.0;
    statReadbackMaxMs_ = 0.0;
    statFullReadbacks_ = 0;
    return true;
}

void CaptureSource::SetVideoMode(bool enabled) {
    if (videoMode_ == enabled) {
        return;
    }
    videoMode_ = enabled;
    if (!enabled) {
        // CPU の読み戻しに戻る。buffer_ は動画モード中は更新していないので、次の Frame() では
        // 古い内容のまま返さず画面全体を読み直す。また古い解像度の GPU テクスチャを残さない
        needFullReadback_ = true;
        videoTexture_ = nullptr;
        videoTextureWidth_ = 0;
        videoTextureHeight_ = 0;
    }
}

}  // namespace

bool ListMonitors(std::vector<MonitorInfo>* monitors, std::string* error) {
    std::vector<MonitorEntry> entries;
    if (!EnumMonitors(&entries, error)) {
        return false;
    }
    // key は一覧を出すときだけ引く（開き直しの探索では使わない）
    const std::map<std::string, std::string> devicePaths = MonitorDevicePaths();
    monitors->clear();
    for (const MonitorEntry& entry : entries) {
        MonitorInfo info = entry.info;
        const auto path = devicePaths.find(info.deviceName);
        info.key = MakeMonitorKey(path != devicePaths.end() ? path->second : info.deviceName);
        monitors->push_back(info);
    }
    return true;
}

std::unique_ptr<FrameSource> OpenCaptureSource(int monitorIndex, bool captureCursor,
                                               bool useDirtyRegions, const CaptureLimits& limits,
                                               std::string* error) {
    // FrameArrived は MTA のワーカースレッドに来る。メインスレッドも MTA にそろえる
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
    } catch (const winrt::hresult_error& e) {
        *error = "cannot initialize the Windows Runtime: " + HresultText(e);
        return nullptr;
    }

    auto source = std::make_unique<CaptureSource>();
    if (!source->Open(monitorIndex, captureCursor, useDirtyRegions, limits, error)) {
        return nullptr;
    }
    return source;
}

}  // namespace qvdp
