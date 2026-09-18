// Windows.Graphics.Capture による実モニタのキャプチャ。
//
// 流れ:
//   1. FrameArrived（フレームプールのワーカースレッド）で最新フレームだけを手元に残す
//   2. Frame（メインスレッド）がそれを受け取り、staging テクスチャへ CopyResource → Map で読み戻す
//   3. 行ピッチを詰めて BGRA8 の width*height*4 にし、あとは既存の HashAllTiles / CollectTiles に任せる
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

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Security.Authorization.AppCapabilityAccess.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <set>
#include <thread>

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
// D3D デバイスを作り直す試行。失敗が続けば復旧不能とする
constexpr int kDeviceRecreateAttempts = 3;
constexpr auto kDeviceRecreateDelay = std::chrono::seconds(1);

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

    bool Open(int monitorIndex, bool captureCursor, const CaptureLimits& limits,
              std::string* error);

    const std::vector<uint8_t>& Frame(int frameIndex) override;
    bool Updated() const override { return updated_; }
    SourceState State() const override;
    std::string StateReason() const override;
    bool TakeCaptureStats(CaptureStats* stats) override;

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

    void OnFrameArrived(const wgc::Direct3D11CaptureFramePool& pool,
                        const wgd::Direct3D11::IDirect3DDevice& device, uint64_t generation);
    void OnItemClosed(uint64_t generation);

    // frame を buffer_ に読み戻す。使えないフレームなら false（buffer_ は前のまま）
    bool ReadBack(const wgc::Direct3D11CaptureFrame& frame);
    void EnsureStaging(int width, int height);
    // 送れるサイズか。送れなければ理由を入れて false
    bool FitsLimits(int width, int height, std::string* reason) const;
    void LogOnce(LogSite site, const winrt::hresult_error& e, const char* what);

    int monitorIndex_ = 0;
    std::string deviceName_;  // 起動時に index から決まったデバイス名。開き直しはこの名前だけを探す
    bool captureCursor_ = true;
    CaptureLimits limits_;

    winrt::com_ptr<ID3D11Device> d3dDevice_;
    winrt::com_ptr<ID3D11DeviceContext> context_;
    winrt::com_ptr<ID3D11Texture2D> staging_;
    int stagingWidth_ = 0;
    int stagingHeight_ = 0;

    wgd::Direct3D11::IDirect3DDevice device_{nullptr};
    wgc::GraphicsCaptureItem item_{nullptr};
    wgc::Direct3D11CaptureFramePool framePool_{nullptr};
    wgc::GraphicsCaptureSession session_{nullptr};
    wgc::Direct3D11CaptureFramePool::FrameArrived_revoker frameArrivedRevoker_;
    wgc::GraphicsCaptureItem::Closed_revoker closedRevoker_;

    // latestMutex_ で守るもの。FrameArrived のスレッドとメインスレッドの両方が触る
    std::mutex latestMutex_;
    wgc::Direct3D11CaptureFrame latest_{nullptr};  // FrameArrived が置き、Frame が取る
    uint64_t sessionGeneration_ = 0;               // StopSession のたびに進める
    winrt::Windows::Graphics::SizeInt32 poolSize_{};  // フレームプールのバッファサイズ

    std::atomic<size_t> arrivedFrames_{0};
    std::atomic<bool> monitorClosed_{false};
    std::atomic<bool> deviceLost_{false};
    std::atomic<int> handlersRunning_{0};

    std::mutex logMutex_;
    std::set<uint32_t> loggedCodes_[kSiteCount];

    // ここから下はメインスレッドだけが触る
    std::vector<uint8_t> buffer_;
    bool updated_ = false;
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

bool CaptureSource::Open(int monitorIndex, bool captureCursor, const CaptureLimits& limits,
                         std::string* error) {
    monitorIndex_ = monitorIndex;
    captureCursor_ = captureCursor;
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
            const winrt::Windows::Graphics::SizeInt32 contentSize = frame.ContentSize();
            bool resized = false;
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
                    // 取られていない古いフレームは閉じてプールに返す。手元には常に最新 1 枚だけ
                    if (latest_ != nullptr) {
                        latest_.Close();
                    }
                    latest_ = frame;
                }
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
            deviceLost_.store(true);
        } else {
            LogOnce(kSiteFrameArrived, e, "frame handling failed");
        }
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
    handlersRunning_.fetch_sub(1);
}

const std::vector<uint8_t>& CaptureSource::Frame(int frameIndex) {
    (void)frameIndex;  // 番号ではなく、その時点で最新の画面を返す
    updated_ = false;
    if (failed_) {
        return buffer_;
    }

    if (deviceLost_.load()) {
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
    {
        std::lock_guard<std::mutex> lock(latestMutex_);
        frame = std::move(latest_);
        latest_ = nullptr;
    }
    if (frame == nullptr) {
        // WGC は画面が変わったときしかフレームをくれない。前回の内容をそのまま返す
        return buffer_;
    }

    try {
        updated_ = ReadBack(frame);
        frame.Close();
    } catch (const winrt::hresult_error& e) {
        updated_ = false;
        if (IsDeviceLost(e.code().value)) {
            frame = nullptr;
            RecoverDevice();
        } else {
            LogOnce(kSiteReadback, e, "readback failed");
        }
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

bool CaptureSource::ReadBack(const wgc::Direct3D11CaptureFrame& frame) {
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
    if (desc.Width == static_cast<UINT>(size.Width) &&
        desc.Height == static_cast<UINT>(size.Height)) {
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
    statReadbackMs_ += elapsedMs;
    statReadbackMaxMs_ = std::max(statReadbackMaxMs_, elapsedMs);

    width_ = size.Width;
    height_ = size.Height;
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
    winrt::check_hresult(d3dDevice_->CreateTexture2D(&desc, nullptr, staging_.put()));
    stagingWidth_ = width;
    stagingHeight_ = height;
}

bool CaptureSource::TakeCaptureStats(CaptureStats* stats) {
    stats->arrivedFrames = arrivedFrames_.exchange(0);
    stats->readbacks = statReadbacks_;
    stats->readbackMs = statReadbackMs_;
    stats->readbackMaxMs = statReadbackMaxMs_;
    statReadbacks_ = 0;
    statReadbackMs_ = 0.0;
    statReadbackMaxMs_ = 0.0;
    return true;
}

}  // namespace

bool ListMonitors(std::vector<MonitorInfo>* monitors, std::string* error) {
    std::vector<MonitorEntry> entries;
    if (!EnumMonitors(&entries, error)) {
        return false;
    }
    monitors->clear();
    for (const MonitorEntry& entry : entries) {
        monitors->push_back(entry.info);
    }
    return true;
}

std::unique_ptr<FrameSource> OpenCaptureSource(int monitorIndex, bool captureCursor,
                                               const CaptureLimits& limits, std::string* error) {
    // FrameArrived は MTA のワーカースレッドに来る。メインスレッドも MTA にそろえる
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
    } catch (const winrt::hresult_error& e) {
        *error = "cannot initialize the Windows Runtime: " + HresultText(e);
        return nullptr;
    }

    auto source = std::make_unique<CaptureSource>();
    if (!source->Open(monitorIndex, captureCursor, limits, error)) {
        return nullptr;
    }
    return source;
}

}  // namespace qvdp
