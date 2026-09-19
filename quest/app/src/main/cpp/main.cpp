#include <android_native_app_glue.h>
#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>

#include "hud_overlay.h"
#include "lan_discovery.h"
#include "layer_viewer.h"
#include "log.h"
#include "net_client.h"
#include "params.h"
#include "screen_layout.h"
#include "screen_ui.h"
#include "status_hud.h"
#include "video_decoder.h"
#include "xr_context.h"

namespace {

constexpr auto kParamsPollInterval = std::chrono::milliseconds(500);
// セッション停止中（READY 待ちや pause 中）に OpenXR イベントを取りこぼさないためのポーリング間隔
constexpr int kIdlePollTimeoutMs = 100;
// 画面の配置が変わってから保存するまでの時間（ドラッグ中に毎フレーム書かないように）
constexpr auto kLayoutSaveDelay = std::chrono::seconds(1);
// layout.txt として読む最大サイズ。これより大きいファイルは壊れているとみなす
constexpr size_t kMaxLayoutFileBytes = 4096;
// 画像の縦横比が分かるまで（最初のフレームより前）のヒットテストに使う値
constexpr float kDefaultAspect = 16.0f / 9.0f;

// 画面の配置（ScreenLayout）と、その保存（internalDataPath/layout.txt）
struct LayoutStore {
    std::string path;  // 空なら保存しない
    ScreenLayout layout;
    bool placed = false;  // layout.pose が有効か（保存から読めた・頭の正面に置いた）
    bool dirty = false;
    std::chrono::steady_clock::time_point changedAt;

    void MarkChanged() {
        dirty = true;
        changedAt = std::chrono::steady_clock::now();
    }

    void SaveIfDue() {
        if (dirty && std::chrono::steady_clock::now() - changedAt >= kLayoutSaveDelay) {
            Save();
        }
    }

    // 一時ファイルに書いてから rename する（書き込み途中で落ちても前の内容が残る）
    void Save() {
        dirty = false;
        if (path.empty() || !placed) {
            return;
        }
        const std::string text = SerializeLayout(layout);
        const std::string temp = path + ".tmp";
        FILE* file = std::fopen(temp.c_str(), "wb");
        if (file == nullptr) {
            LOGW("layout: cannot open %s: %s", temp.c_str(), std::strerror(errno));
            return;
        }
        const bool written = std::fwrite(text.data(), 1, text.size(), file) == text.size();
        const bool closed = std::fclose(file) == 0;
        if (!written || !closed || std::rename(temp.c_str(), path.c_str()) != 0) {
            LOGW("layout: failed to save %s: %s", path.c_str(), std::strerror(errno));
            std::remove(temp.c_str());
            return;
        }
        LOGI("layout saved: position=(%.3f, %.3f, %.3f) distance=%.2f angle=%.1f curve=%.2f sharpen=%d",
             layout.pose.position.x, layout.pose.position.y, layout.pose.position.z, layout.distance,
             layout.angleDeg, layout.curve, layout.sharpen ? 1 : 0);
    }

    // 保存があれば読む。壊れた値・範囲外は defaults の値にする。pose が読めなければ placed は false のまま
    void Load(const ScreenLayout& defaults) {
        layout = defaults;
        placed = false;
        if (path.empty()) {
            return;
        }
        FILE* file = std::fopen(path.c_str(), "rb");
        if (file == nullptr) {
            LOGI("layout: %s not found; using the defaults", path.c_str());
            return;
        }
        std::string text;
        char buffer[512];
        size_t read = 0;
        while (text.size() <= kMaxLayoutFileBytes && (read = std::fread(buffer, 1, sizeof(buffer), file)) > 0) {
            text.append(buffer, read);
        }
        std::fclose(file);
        if (text.size() > kMaxLayoutFileBytes) {
            LOGW("layout: %s is too large; using the defaults", path.c_str());
            return;
        }
        placed = ParseLayout(text, defaults, &layout);
        LOGI("layout loaded: pose=%s distance=%.2f angle=%.1f curve=%.2f sharpen=%d",
             placed ? "saved" : "recenter", layout.distance, layout.angleDeg, layout.curve, layout.sharpen ? 1 : 0);
    }
};

// 接続先（debug.vellum.host / port の明示値と、LAN 探索で見つけてつながった接続先）の保存
// （internalDataPath/connection.txt）。
// 一度 Wi-Fi の接続先を setprop すれば（または探索でつながれば）、以後は setprop が空でも（再起動後も）そこへつなぎに行く
struct ConnectionStore {
    std::string path;  // 空なら保存しない
    ConnectionEndpoint saved;
    bool hasSaved = false;

    const ConnectionEndpoint* Saved() const { return hasSaved ? &saved : nullptr; }

    // 保存があれば読む。壊れている・知らない版なら保存なし（既定の接続先）として扱う
    void Load() {
        hasSaved = false;
        if (path.empty()) {
            return;
        }
        FILE* file = std::fopen(path.c_str(), "rb");
        if (file == nullptr) {
            LOGI("connection: %s not found; using the default endpoint", path.c_str());
            return;
        }
        std::string text;
        char buffer[256];
        size_t read = 0;
        while (text.size() <= kMaxConnectionFileBytes && (read = std::fread(buffer, 1, sizeof(buffer), file)) > 0) {
            text.append(buffer, read);
        }
        std::fclose(file);
        if (text.size() > kMaxConnectionFileBytes) {
            LOGW("connection: %s is too large; using the default endpoint", path.c_str());
            return;
        }
        hasSaved = ParseConnection(text, &saved);
        if (hasSaved) {
            LOGI("connection loaded: %s:%d", saved.host.c_str(), saved.port);
        } else {
            LOGW("connection: %s is invalid; using the default endpoint", path.c_str());
        }
    }

    // params の接続先が setprop の明示値で、保存と違えば保存する。
    // 書き込みに失敗してもこの実行中は新しい値を保存値として使う（500ms ごとに書き直そうとしないように）
    void Update(const Params& params) {
        ResolvedEndpoint resolved;
        resolved.host = params.host;
        resolved.port = params.port;
        resolved.explicitHost = params.hostExplicit;
        if (!ShouldSaveConnection(resolved, Saved())) {
            return;
        }
        SaveEndpoint(ConnectionEndpoint{params.host, params.port});
    }

    // endpoint を保存する（保存と同じなら何もしない）。LAN 探索で見つけた接続先につながったときにも使う
    void SaveEndpoint(const ConnectionEndpoint& endpoint) {
        if (hasSaved && saved == endpoint) {
            return;
        }
        saved = endpoint;
        hasSaved = true;
        if (path.empty()) {
            return;
        }
        // 一時ファイルに書いてから rename する（書き込み途中で落ちても前の内容が残る）
        const std::string text = SerializeConnection(saved);
        const std::string temp = path + ".tmp";
        FILE* file = std::fopen(temp.c_str(), "wb");
        if (file == nullptr) {
            LOGW("connection: cannot open %s: %s", temp.c_str(), std::strerror(errno));
            return;
        }
        const bool written = std::fwrite(text.data(), 1, text.size(), file) == text.size();
        const bool closed = std::fclose(file) == 0;
        if (!written || !closed || std::rename(temp.c_str(), path.c_str()) != 0) {
            LOGW("connection: failed to save %s: %s", path.c_str(), std::strerror(errno));
            std::remove(temp.c_str());
            return;
        }
        LOGI("connection saved: %s:%d", saved.host.c_str(), saved.port);
    }
};

// 保存が無い・壊れているときの既定値。setprop（未設定なら angle 70 / radius 20 / flags bit0）から作る
ScreenLayout LayoutFromParams(const Params& params) {
    ScreenLayout layout;
    layout.angleDeg = std::clamp(params.angleDeg, kMinAngleDeg, kMaxAngleDeg);
    layout.distance = std::clamp(params.radius, kMinDistance, kMaxDistance);
    layout.curve = 1.0f;
    layout.sharpen = (params.flags & 0x1) != 0;
    return layout;
}

// 起動後に setprop の angle / radius / quad / flags bit0 が変わったときだけ layout に反映する。変えたら true
bool ApplyParamChanges(const Params& before, const Params& after, bool moveAlongHead, const Vec3f& head,
                       ScreenLayout* layout) {
    bool changed = false;
    if (after.angleDeg != before.angleDeg) {
        layout->angleDeg = std::clamp(after.angleDeg, kMinAngleDeg, kMaxAngleDeg);
        changed = true;
    }
    if (after.radius != before.radius) {
        if (moveAlongHead) {
            SetLayoutDistance(layout, head, after.radius);
        } else {
            layout->distance = std::clamp(after.radius, kMinDistance, kMaxDistance);
        }
        changed = true;
    }
    if (after.quad != before.quad) {
        layout->curve = after.quad != 0 ? 0.0f : 1.0f;
        changed = true;
    }
    if ((after.flags & 0x1) != (before.flags & 0x1)) {
        layout->sharpen = (after.flags & 0x1) != 0;
        changed = true;
    }
    return changed;
}

// 表示の開始・停止は OpenXR のセッション状態で制御するので、Android 側のライフサイクルはログだけ残す。
// 一時停止時だけ、未保存の画面の配置を保存する（userData は android_main の LayoutStore）
void OnAppCmd(android_app* app, int32_t cmd) {
    switch (cmd) {
        case APP_CMD_RESUME:
            LOGI("APP_CMD_RESUME");
            break;
        case APP_CMD_PAUSE:
            LOGI("APP_CMD_PAUSE");
            if (app->userData != nullptr) {
                auto* store = static_cast<LayoutStore*>(app->userData);
                if (store->dirty) {
                    store->Save();
                }
            }
            break;
        case APP_CMD_DESTROY:
            LOGI("APP_CMD_DESTROY");
            break;
        default:
            break;
    }
}

// steady_clock（Android の libc++ では CLOCK_MONOTONIC）。受信スレッドの時刻と同じ時計
int64_t NowMicros() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// 負の値も含めて [0, count) に折り返す
size_t WrapIndex(long value, size_t count) {
    const long n = static_cast<long>(count);
    return static_cast<size_t>(((value % n) + n) % n);
}

// HEVC デコーダの状態。Init/Shutdown は EGL コンテキストがカレントなこのスレッド（android_main）から行う
struct VideoDecoderState {
    VideoDecoder decoder;
    bool ready = false;
    int width = 0;
    int height = 0;
    // 直前に Init が失敗した解像度。毎フレーム再試行してログを溢れさせないようにする
    int failedWidth = 0;
    int failedHeight = 0;
};

// net が伝える config（flags のサーバー側 hevc 対応と width/height）と debug.vellum.video を見て、
// 動画デコーダの初期化・再初期化・破棄を判断する。準備できたデコーダは net に渡し、
// 受信スレッドが hevc_frame をそのまま QueueAccessUnit できるようにする
void UpdateVideoDecoder(JNIEnv* env, NetClient* net, const Params& params, bool netMode,
                        VideoDecoderState* state) {
    net->SetVideoEnabled(params.video != 0);

    qvdp::ScreenConfig config;
    const bool wantDecoder = netMode && params.video != 0 && net->GetConfig(&config) &&
                             (config.flags & qvdp::kConfigFlagHevcCapable) != 0;

    if (!wantDecoder) {
        if (state->ready) {
            LOGI("video decoder shutdown (video mode not wanted)");
            // 受信スレッドが decoder を使い切っていることを保証してから Shutdown する
            // （net_client.cpp: SetVideoDecoder(nullptr) は videoMutex_ を取ってポインタを
            // クリアするので、これが返った時点で QueueAccessUnit/Reset の呼び出しは進行中でない）
            net->SetVideoDecoder(nullptr, 0, 0);
            state->decoder.Shutdown();
            state->ready = false;
        }
        return;
    }

    if (state->ready && (state->width != config.width || state->height != config.height)) {
        LOGI("video decoder reinit: %dx%d -> %dx%d", state->width, state->height, config.width,
             config.height);
        net->SetVideoDecoder(nullptr, 0, 0);
        state->decoder.Shutdown();
        state->ready = false;
    }
    if (state->ready) {
        return;
    }
    if (config.width == state->failedWidth && config.height == state->failedHeight) {
        return;
    }

    std::string error;
    if (!state->decoder.Init(env, config.width, config.height, params.decoder, &error)) {
        LOGE("video decoder init failed: %s; staying on tile_batch", error.c_str());
        state->failedWidth = config.width;
        state->failedHeight = config.height;
        return;
    }
    state->ready = true;
    state->width = config.width;
    state->height = config.height;
    state->failedWidth = 0;
    state->failedHeight = 0;
    net->SetVideoDecoder(&state->decoder, state->width, state->height);
    LOGI("video decoder ready: %dx%d", state->width, state->height);
}

// LAN 探索（docs/protocol.md「LAN 探索」）の反映。params のポーリングごとに呼び、今つなぐ先を NetClient に渡す。
// 探索するのは明示値が無く、まだつながっていない間だけ。見つけた接続先につながったら connection.txt に保存する
LanDiscoveryDecision UpdateLanDiscovery(const Params& params, NetClient& net, LanDiscovery& discovery,
                                        LanEndpointSelector& selector, ConnectionStore& store) {
    LanDiscoveryInput input;
    input.hostExplicit = params.hostExplicit;
    input.base = ConnectionEndpoint{params.host, params.port};
    input.connected = net.ConnectedEndpoint(&input.connectedTo.host, &input.connectedTo.port);
    input.hasReply = discovery.TakeReply(&input.reply);
    input.nowMs = NowMicros() / 1000;
    LanDiscoveryDecision decision = selector.Update(input);
    decision.search = decision.search && net.Available();
    if (decision.save) {
        store.SaveEndpoint(decision.target);
    }
    discovery.SetActive(decision.search);
    net.SetEndpoint(decision.target.host, decision.target.port);
    return decision;
}

// 接続状態の表示（HUD）用。net / viewer の既存の情報と、LAN 探索で決めた接続先から入力を組み立てる
// （docs/tasks.md フェーズ7）
HudInput MakeHudInput(const LanDiscoveryDecision& lan, NetClient& net, const LayerViewer& viewer) {
    HudInput input;
    input.hostConfigured = !lan.target.host.empty();
    input.host = lan.target.host;
    input.port = lan.target.port;
    input.searchingLan = lan.search;
    input.connected = net.Connected();
    qvdp::ScreenConfig config;
    const bool hasConfig = net.Connected() && net.GetConfig(&config);
    input.receivingVideo = hasConfig && viewer.NetVideoActive();
    input.receivingTiles = hasConfig && !viewer.NetVideoActive();
    input.lastError = net.LastError();
    return input;
}

// 比較記録用に、現在の全状態を 1 行で出す
void LogState(const char* reason, const Params& params, const ScreenLayout& layout, size_t imageIndex,
              const LayerViewer& viewer, const XrContext& xr, const NetClient& net) {
    const bool cylinder = xr.hasCylinder && layout.curve > kFlatCurve;
    LOGI("state(%s): image=%zu/%zu \"%s\" %dx%d angle=%.1f radius=%.2f curve=%.2f srgb=%d flags=0x%x"
         "[sharpen=%d supersample=%d settings_ext=%d] layer=%s recenter=%s "
         "refresh=%d(%.1fHz) net=%s(%s:%d) tiles=%llu resend=%llu connect_attempts=%llu",
         reason, imageIndex, viewer.ImageCount(), viewer.ImageName(imageIndex).c_str(),
         viewer.ImageWidth(imageIndex), viewer.ImageHeight(imageIndex), layout.angleDeg, layout.distance,
         layout.curve, params.srgb, params.flags, layout.sharpen ? 1 : 0, (params.flags & 0x2) ? 1 : 0,
         xr.hasLayerSettings ? 1 : 0, cylinder ? "cylinder" : "quad", params.recenter.c_str(),
         params.refresh, xr.displayRefreshRate, net.StatusText(),
         params.host.empty() ? "-" : params.host.c_str(), params.port,
         static_cast<unsigned long long>(net.ReceivedTiles()),
         static_cast<unsigned long long>(net.ResendRequests()),
         static_cast<unsigned long long>(net.ReconnectAttempts()));
}

}  // namespace

void android_main(android_app* app) {
    // OpenXR ローダーとランタイムはこのスレッドから JNI を使う
    JNIEnv* env = nullptr;
    if (app->activity->vm->AttachCurrentThread(&env, nullptr) != JNI_OK) {
        LOGE("AttachCurrentThread failed");
        ANativeActivity_finish(app->activity);
        return;
    }

    // 一時停止時の保存（OnAppCmd）で使う。OnAppCmd はこのスレッドの ALooper_pollOnce から呼ばれる
    LayoutStore layoutStore;
    app->userData = &layoutStore;
    app->onAppCmd = OnAppCmd;

    XrContext xr;
    LayerViewer viewer;
    ControllerInput controller;
    NetClient net;
    VideoDecoderState videoDecoderState;
    HudOverlay hud;
    HudTracker hudTracker;
    ControlBarOverlay controlBar;
    CursorOverlay cursor;
    ScreenInteraction interaction;

    bool initialized = xr.Init(app);
    if (initialized) {
        // config の寸法検証にランタイムの上限を使うので、Init の後に起動する。
        // 起動に失敗しても静止画モードとしては動くので続行する
        if (!net.Init(xr.maxSwapchainWidth, xr.maxSwapchainHeight)) {
            LOGW("the network client is unavailable; staying in the still image mode");
        }
        // 画像の列挙で maxSwapchainImage を使うので、Init の後に読む
        viewer.Init(xr.session, xr.maxSwapchainWidth, xr.maxSwapchainHeight);
        if (app->activity->externalDataPath != nullptr) {
            const std::string imageDir = std::string(app->activity->externalDataPath) + "/images";
            viewer.LoadImages(imageDir.c_str());
        } else {
            LOGW("externalDataPath is unavailable; showing the built-in test pattern");
            viewer.LoadImages(nullptr);
        }
        if (!controller.Init(xr.instance, xr.session)) {
            // 入力が無くても setprop で切り替えられるので続行する
            LOGW("controller input is unavailable");
        }
        // 用意できなくても致命的にはしない（HUD なしで動く。hud_overlay.cpp 参照）
        hud.Init(xr.session);
        // 操作バー・カーソルも用意できなければ出さないだけ（つかむ操作は使える）
        controlBar.Init(xr.session);
        cursor.Init(xr.session);
    } else {
        LOGE("OpenXR initialization failed");
    }

    // 画面の配置と接続先の保存先。接続先は ReadParams の前に読む（setprop が空なら保存値を使うため）
    ConnectionStore connectionStore;
    if (app->activity->internalDataPath != nullptr) {
        const std::string dir = app->activity->internalDataPath;
        if (mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) {
            LOGW("layout: cannot create %s: %s", dir.c_str(), std::strerror(errno));
        }
        layoutStore.path = dir + "/layout.txt";
        connectionStore.path = dir + "/connection.txt";
    } else {
        LOGW("internalDataPath is unavailable; the screen layout and the endpoint are not saved");
    }
    connectionStore.Load();

    Params params = ReadParams(connectionStore.Saved());
    connectionStore.Update(params);
    // LAN 探索。接続先は params（明示値 > 保存値 > 既定）を基に LanEndpointSelector が決める
    LanDiscovery lanDiscovery;
    LanEndpointSelector lanSelector;
    LanDiscoveryDecision lanDecision;
    if (initialized) {
        lanDiscovery.Init();
    }
    size_t imageIndex = initialized ? WrapIndex(params.image, viewer.ImageCount()) : 0;
    // 画面の配置。保存があればそれを使い、無ければ setprop の値から作って最初の頭部 pose の正面に置く
    layoutStore.Load(LayoutFromParams(params));
    if (initialized) {
        lanDecision = UpdateLanDiscovery(params, net, lanDiscovery, lanSelector, connectionStore);
        xr.RequestRefreshRate(params.refresh);
        viewer.SetProbe(params.probe);
        LogState("start", params, layoutStore.layout, imageIndex, viewer, xr, net);
        hud.SetState(hudTracker.Update(MakeHudInput(lanDecision, net, viewer), NowMicros()));
    }
    auto nextParamsPoll = std::chrono::steady_clock::now() + kParamsPollInterval;

    // アプリ復帰（FOCUSED 復帰）で count=0 の resend_req を送るための直前の状態
    XrSessionState previousSessionState = xr.sessionState;

    // 保存から pose が読めなければ、最初に頭部 pose が取れたときに正面へ置く
    bool recenterRequested = !layoutStore.placed;
    // 最後に取れた頭の位置（setprop の radius を視聴者→画面の方向に沿って反映するのに使う）
    Vec3f lastHead;
    bool hasLastHead = false;
    float aspect = kDefaultAspect;
    XrTime lastDisplayTime = 0;

    bool finishRequested = false;
    if (!initialized) {
        ANativeActivity_finish(app->activity);
        finishRequested = true;
    }

    while (!app->destroyRequested) {
        // Android のライフサイクルイベント。
        // 終了待ちならイベントが来るまでブロックし、セッション停止中は OpenXR イベントを見るため
        // 100ms で抜ける。セッション実行中は xrWaitFrame が待つのでブロックしない
        for (;;) {
            const int timeoutMs = finishRequested ? -1 : (!xr.sessionRunning ? kIdlePollTimeoutMs : 0);
            android_poll_source* source = nullptr;
            const int id = ALooper_pollOnce(timeoutMs, nullptr, nullptr, reinterpret_cast<void**>(&source));
            if (id < 0) {
                break;
            }
            if (source != nullptr) {
                source->process(app, source);
            }
            if (app->destroyRequested) {
                break;
            }
        }
        if (app->destroyRequested || finishRequested) {
            continue;
        }

        xr.PollEvents();
        if (xr.exitRequested) {
            LOGI("exit requested by the runtime");
            ANativeActivity_finish(app->activity);
            finishRequested = true;
            continue;
        }
        // 停止中に届かなかった差分は判別できないので、復帰したら全画面の再送を要求する
        if (xr.sessionState == XR_SESSION_STATE_FOCUSED &&
            previousSessionState != XR_SESSION_STATE_FOCUSED) {
            net.RequestFullResend();
        }
        previousSessionState = xr.sessionState;
        if (!xr.sessionRunning) {
            // 停止・一時停止中は探索の問い合わせを出さない（再開後の最初のポーリングで決め直す）
            lanDiscovery.SetActive(false);
            continue;
        }

        // setprop の反映（500ms 毎）
        bool stateChanged = false;
        const auto now = std::chrono::steady_clock::now();
        if (now >= nextParamsPoll) {
            nextParamsPoll = now + kParamsPollInterval;
            const Params latest = ReadParams(connectionStore.Saved());
            connectionStore.Update(latest);
            if (latest != params) {
                // ネットワークモードでは表示内容が受信側で決まるので、画像切替は受け付けない
                if (latest.image != params.image && latest.host.empty()) {
                    // setprop 側で image が変わったら、コントローラーで送った位置より優先する
                    imageIndex = WrapIndex(latest.image, viewer.ImageCount());
                }
                if (latest.recenter != params.recenter) {
                    recenterRequested = true;
                }
                if (ApplyParamChanges(params, latest, layoutStore.placed && hasLastHead, lastHead,
                                      &layoutStore.layout)) {
                    layoutStore.MarkChanged();
                }
                params = latest;
                xr.RequestRefreshRate(params.refresh);
                viewer.SetProbe(params.probe);
                stateChanged = true;
            }
            // 接続先（LAN 探索を含む）。接続状態で探索の開始・停止が変わるので、params が変わっていなくても毎回呼ぶ
            lanDecision = UpdateLanDiscovery(params, net, lanDiscovery, lanSelector, connectionStore);
            // 接続状態の表示（HUD）。3 秒での非表示判定があるので、params が変わっていなくても毎回呼ぶ
            hud.SetState(hudTracker.Update(MakeHudInput(lanDecision, net, viewer), NowMicros()));
        }
        const bool netMode = !params.host.empty() && net.Available();
        // config（サーバーの hevc 対応・解像度）と debug.vellum.video に合わせてデコーダを用意する。
        // Init/Shutdown は EGL コンテキストがカレントなこのスレッドから行う必要がある
        UpdateVideoDecoder(env, &net, params, netMode, &videoDecoderState);

        // コントローラー A/B による画像送りと、左 X ボタンによる再センタリング。
        // ネットワークモード中も xrSyncActions は毎フレーム回して結果だけ捨てる。
        // 同期を止めると押しっぱなしの状態が溜まり、静止画モードへ戻った瞬間に誤って送られる
        bool recenterButtonPressed = false;
        const int step = controller.PollImageStep(xr.sessionState, &recenterButtonPressed);
        if (!netMode && step != 0) {
            imageIndex = WrapIndex(static_cast<long>(imageIndex) + step, viewer.ImageCount());
            stateChanged = true;
        }
        if (recenterButtonPressed) {
            // debug.vellum.recenter と同じ再センタリングを、setprop を使わずに起こす
            recenterRequested = true;
        }
        if (stateChanged) {
            LogState("changed", params, layoutStore.layout, imageIndex, viewer, xr, net);
        }

        XrFrameWaitInfo waitInfo{XR_TYPE_FRAME_WAIT_INFO};
        XrFrameState frameState{XR_TYPE_FRAME_STATE};
        if (!XrCheck(xr.instance, xrWaitFrame(xr.session, &waitInfo, &frameState), "xrWaitFrame")) {
            continue;
        }
        XrFrameBeginInfo beginInfo{XR_TYPE_FRAME_BEGIN_INFO};
        if (!XrCheck(xr.instance, xrBeginFrame(xr.session, &beginInfo), "xrBeginFrame")) {
            continue;
        }

        if (xr.ConsumeLocalSpaceChanged()) {
            recenterRequested = true;
        }
        XrPosef head;
        const bool hasHead = xr.LocateHead(frameState.predictedDisplayTime, &head);
        if (hasHead) {
            lastHead = FromXrPose(head).position;
            hasLastHead = true;
        }
        if (recenterRequested && hasHead) {
            // 頭の yaw・pitch 方向の distance 先に画面中心を置き、画面を視聴者に向ける（distance・angle・curve は保つ）
            float yawDeg = 0.0f;
            float pitchDeg = 0.0f;
            MakeYawPitchPose(head, &yawDeg, &pitchDeg);
            RecenterLayout(&layoutStore.layout, FromXrPose(head));
            layoutStore.placed = true;
            layoutStore.MarkChanged();
            recenterRequested = false;
            LOGI("recenter: position=(%.3f, %.3f, %.3f) yaw=%.1fdeg pitch=%.1fdeg", head.position.x,
                 head.position.y, head.position.z, yawDeg, pitchDeg);
        }
        const float dtSeconds =
            lastDisplayTime != 0
                ? std::clamp(static_cast<float>(frameState.predictedDisplayTime - lastDisplayTime) * 1e-9f, 0.0f,
                             0.1f)
                : 0.0f;
        lastDisplayTime = frameState.predictedDisplayTime;

        const XrCompositionLayerBaseHeader* layer = nullptr;
        const bool ready =
            frameState.shouldRender && layoutStore.placed &&
            (netMode ? viewer.PrepareNetFrame(&net, videoDecoderState.ready ? &videoDecoderState.decoder
                                                                            : nullptr,
                                              params.srgb != 0)
                     : viewer.PrepareFrame(imageIndex, params.srgb != 0));
        if (ready && viewer.AspectRatio() > 0.0f) {
            aspect = viewer.AspectRatio();
        }

        // レイでの操作（つかむ・操作バー）。画面を出さないフレームでは手を無効として渡し、
        // つかみ・ドラッグを終わらせる（見えていない画面は操作しない）
        if (layoutStore.placed && hasHead) {
            HandInput hands[2];
            if (ready) {
                controller.ReadHands(xr.localSpace, frameState.predictedDisplayTime, hands);
            }
            if (interaction.Update(&layoutStore.layout, aspect, xr.hasCylinder, FromXrPose(head).position, hands,
                                   dtSeconds, NowMicros())) {
                layoutStore.MarkChanged();
            }
        }
        layoutStore.SaveIfDue();

        if (ready) {
            const LayerShape shape = ComputeLayerShape(layoutStore.layout, aspect, xr.hasCylinder);
            LayerOptions options;
            options.useCylinder = shape.cylinder;
            options.pose = ToXrPose(shape.pose);
            options.centralAngleRad = shape.centralAngle;
            options.radius = shape.radius;
            options.quadWidth = shape.width;
            options.useLayerSettings = xr.hasLayerSettings;
            // bit0（シャープニング）は ScreenLayout、bit1（スーパーサンプリング）は従来どおり setprop
            options.qualityFlags = (layoutStore.layout.sharpen ? 0x1 : 0) | (params.flags & 0x2);
            layer = viewer.BuildLayer(xr.localSpace, options);
        }

        // 操作バー（レイが画面か操作バーに当たっている間と、外れてから 3 秒）
        const XrCompositionLayerBaseHeader* barLayer = nullptr;
        if (layer != nullptr && interaction.BarVisible()) {
            controlBar.SetContent(layoutStore.layout, interaction.ActiveControl(), interaction.HoveredControl());
            if (controlBar.PrepareFrame()) {
                barLayer = controlBar.BuildLayer(xr.localSpace, interaction.Bar());
            }
        }

        // 接続状態の表示（HUD）。3 秒で非表示になった後や静止画モードでは PrepareFrame 自体を呼ばない
        // （Visible() が false）ので、毎フレーム描き直したりアップロードし直したりはしない。
        // 画面の下端のすぐ下に置く（画面を出していなければ画面の位置に置く）
        const XrCompositionLayerBaseHeader* hudLayer = nullptr;
        if (frameState.shouldRender && layoutStore.placed && hud.PrepareFrame()) {
            const float distance = layoutStore.layout.distance;
            const Posef hudPose =
                layer != nullptr ? AttachedQuadPose(layoutStore.layout, aspect, HudOverlay::HeightAt(distance),
                                                    HudOverlay::GapAt(distance), false)
                                 : layoutStore.layout.pose;
            hudLayer = hud.BuildLayer(xr.localSpace, ToXrPose(hudPose), distance);
        }

        // レイの当たり位置のカーソル（最後に重ねる）
        const XrCompositionLayerBaseHeader* cursorLayers[2] = {nullptr, nullptr};
        if (layer != nullptr && (interaction.Cursor(0).visible || interaction.Cursor(1).visible) &&
            cursor.PrepareFrame()) {
            for (int hand = 0; hand < 2; ++hand) {
                if (interaction.Cursor(hand).visible) {
                    cursorLayers[hand] = cursor.BuildLayer(hand, xr.localSpace, interaction.Cursor(hand));
                }
            }
        }

        // アイバッファ（projection layer）は出さない
        const XrCompositionLayerBaseHeader* layers[5];
        uint32_t layerCount = 0;
        for (const XrCompositionLayerBaseHeader* candidate :
             {layer, barLayer, hudLayer, cursorLayers[0], cursorLayers[1]}) {
            if (candidate != nullptr) {
                layers[layerCount++] = candidate;
            }
        }
        XrFrameEndInfo endInfo{XR_TYPE_FRAME_END_INFO};
        endInfo.displayTime = frameState.predictedDisplayTime;
        endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        endInfo.layerCount = layerCount;
        endInfo.layers = layerCount > 0 ? layers : nullptr;
        const bool ended = XrCheck(xr.instance, xrEndFrame(xr.session, &endInfo), "xrEndFrame");

        if (netMode) {
            // 受信からこのフレームの xrEndFrame / 表示予定時刻までの遅延を統計に渡す
            const int64_t endMicros = NowMicros();
            int64_t displayMicros = 0;
            const bool hasDisplay = xr.ToMonotonicMicros(frameState.predictedDisplayTime, &displayMicros);
            viewer.ReportNetLatency(&net, ended && layer != nullptr, endMicros, hasDisplay, displayMicros);
            net.ReportDisplayPeriod(frameState.predictedDisplayPeriod);
        }
    }

    // 受信スレッドは viewer と videoDecoderState.decoder を参照するので、先に止めてから GL 資源を解放する
    lanDiscovery.Shutdown();
    net.Shutdown();
    if (videoDecoderState.ready) {
        videoDecoderState.decoder.Shutdown();
    }
    if (layoutStore.dirty) {
        layoutStore.Save();
    }
    app->userData = nullptr;
    controller.Shutdown();
    cursor.Shutdown();
    controlBar.Shutdown();
    hud.Shutdown();
    viewer.Shutdown();
    xr.Shutdown();
    app->activity->vm->DetachCurrentThread();
}
