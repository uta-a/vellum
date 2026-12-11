#include <android_native_app_glue.h>
#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "audio_player.h"
#include "lan_discovery.h"
#include "layer_viewer.h"
#include "log.h"
#include "net_client.h"
#include "params.h"
#include "screen_layout.h"
#include "screen_ui.h"
#include "spatial_ui.h"
#include "video_decoder.h"
#include "xr_context.h"

namespace {

constexpr auto kParamsPollInterval = std::chrono::milliseconds(500);
constexpr int kIdlePollTimeoutMs = 100;
constexpr auto kLayoutSaveDelay = std::chrono::seconds(1);
constexpr size_t kMaxLayoutFileBytes = 4096;
constexpr float kDefaultAspect = 16.0f / 9.0f;
constexpr int64_t kDockHideAfterMicros = 3000 * 1000;
constexpr int64_t kDockExpandedHideAfterMicros = 6000 * 1000;

struct LayoutStore {
    std::string path;
    std::string fallbackPath;  // screen 0 は従来の layout.txt をフォールバック読み取り
    ScreenLayout layout;
    bool placed = false;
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
    }

    bool LoadFrom(const std::string& filePath, const ScreenLayout& defaults) {
        if (filePath.empty()) {
            return false;
        }
        FILE* file = std::fopen(filePath.c_str(), "rb");
        if (file == nullptr) {
            return false;
        }
        std::string text;
        char buffer[512];
        size_t read = 0;
        while (text.size() <= kMaxLayoutFileBytes &&
               (read = std::fread(buffer, 1, sizeof(buffer), file)) > 0) {
            text.append(buffer, read);
        }
        std::fclose(file);
        if (text.size() > kMaxLayoutFileBytes) {
            return false;
        }
        return ParseLayout(text, defaults, &layout);
    }

    void Load(const ScreenLayout& defaults) {
        layout = defaults;
        placed = LoadFrom(path, defaults);
        if (!placed && !fallbackPath.empty()) {
            placed = LoadFrom(fallbackPath, defaults);
        }
    }
};

struct ConnectionStore {
    std::string path;
    ConnectionEndpoint saved;
    bool hasSaved = false;

    const ConnectionEndpoint* Saved() const { return hasSaved ? &saved : nullptr; }

    void Load() {
        hasSaved = false;
        if (path.empty()) {
            return;
        }
        FILE* file = std::fopen(path.c_str(), "rb");
        if (file == nullptr) {
            return;
        }
        std::string text;
        char buffer[256];
        size_t read = 0;
        while (text.size() <= kMaxConnectionFileBytes &&
               (read = std::fread(buffer, 1, sizeof(buffer), file)) > 0) {
            text.append(buffer, read);
        }
        std::fclose(file);
        if (text.size() > kMaxConnectionFileBytes) {
            return;
        }
        hasSaved = ParseConnection(text, &saved);
    }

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

    void SaveEndpoint(const ConnectionEndpoint& endpoint) {
        if (hasSaved && saved == endpoint) {
            return;
        }
        saved = endpoint;
        hasSaved = true;
        if (path.empty()) {
            return;
        }
        const std::string text = SerializeConnection(saved);
        const std::string temp = path + ".tmp";
        FILE* file = std::fopen(temp.c_str(), "wb");
        if (file == nullptr) {
            return;
        }
        const bool written = std::fwrite(text.data(), 1, text.size(), file) == text.size();
        const bool closed = std::fclose(file) == 0;
        if (!written || !closed || std::rename(temp.c_str(), path.c_str()) != 0) {
            std::remove(temp.c_str());
            return;
        }
        LOGI("connection saved: %s:%d", saved.host.c_str(), saved.port);
    }
};

struct VideoDecoderState {
    VideoDecoder decoder;
    bool ready = false;
    int width = 0;
    int height = 0;
    int failedWidth = 0;
    int failedHeight = 0;
};

struct ScreenSlot {
    uint32_t screenId = 0;
    std::vector<uint8_t> key;
    LayerViewer viewer;
    VideoDecoderState decoder;
    LayoutStore layoutStore;
    float aspect = kDefaultAspect;
    bool renderedThisFrame = false;
    bool pendingAspectAutoSize = false;
};

struct AppPauseContext {
    std::vector<std::unique_ptr<ScreenSlot>>* slots = nullptr;
};

void OnAppCmd(android_app* app, int32_t cmd) {
    switch (cmd) {
        case APP_CMD_RESUME:
            LOGI("APP_CMD_RESUME");
            break;
        case APP_CMD_PAUSE:
            LOGI("APP_CMD_PAUSE");
            if (app->userData != nullptr) {
                auto* ctx = static_cast<AppPauseContext*>(app->userData);
                if (ctx->slots != nullptr) {
                    for (auto& slot : *ctx->slots) {
                        if (slot->layoutStore.dirty) {
                            slot->layoutStore.Save();
                        }
                    }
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

int64_t NowMicros() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

size_t WrapIndex(long value, size_t count) {
    const long n = static_cast<long>(count);
    return static_cast<size_t>(((value % n) + n) % n);
}

ScreenLayout LayoutFromParams(const Params& params) {
    ScreenLayout layout;
    layout.angleDeg = std::clamp(params.angleDeg, kMinAngleDeg, kMaxAngleDeg);
    layout.distance = std::clamp(params.radius, kMinDistance, kMaxDistance);
    layout.curve = 1.0f;
    layout.sharpen = (params.flags & 0x1) != 0;
    return layout;
}

bool ApplyParamChanges(const Params& before, const Params& after, bool moveAlongHead,
                       const Vec3f& head, ScreenLayout* layout) {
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

void UpdateVideoDecoderForSlot(JNIEnv* env, NetClient* net, const Params& params, bool netMode,
                               ScreenSlot* slot) {
    qvdp::ScreenConfig config;
    const bool wantDecoder = netMode && params.video != 0 &&
                             net->GetConfig(&config, slot->screenId) &&
                             (config.flags & qvdp::kConfigFlagHevcCapable) != 0;
    VideoDecoderState* state = &slot->decoder;

    if (!wantDecoder) {
        if (state->ready) {
            net->SetVideoDecoder(nullptr, 0, 0, slot->screenId);
            state->decoder.Shutdown();
            state->ready = false;
        }
        return;
    }

    if (state->ready && (state->width != config.width || state->height != config.height)) {
        net->SetVideoDecoder(nullptr, 0, 0, slot->screenId);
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
        LOGE("video decoder(s%u) init failed: %s; staying on tile_batch", slot->screenId,
             error.c_str());
        state->failedWidth = config.width;
        state->failedHeight = config.height;
        return;
    }
    state->ready = true;
    state->width = config.width;
    state->height = config.height;
    state->failedWidth = 0;
    state->failedHeight = 0;
    net->SetVideoDecoder(&state->decoder, state->width, state->height, slot->screenId);
    LOGI("video decoder(s%u) ready: %dx%d", slot->screenId, state->width, state->height);
}

BarGeometry ComputeDockGeometry(const ScreenLayout& layout, float aspect, bool expanded) {
    const float w = ScreenWidth(layout) * 0.56f;
    const float pixH = static_cast<float>(vellum::ui::DockPixelHeight(expanded));
    const float h = w * (pixH / static_cast<float>(vellum::ui::kDockWidth));
    const float gap = ScreenWidth(layout) * 0.025f;
    BarGeometry g;
    g.width = w;
    g.height = h;
    g.pose = AttachedQuadPose(layout, aspect, h, gap, /*above=*/false);
    return g;
}

BarGeometry ComputeHostCardGeometry(const Posef& head, float distance) {
    const float d = std::clamp(distance, 1.4f, 2.6f);
    ScreenLayout ref;
    ref.distance = d;
    ref.angleDeg = 42.0f;
    ref.curve = 0.0f;
    RecenterLayout(&ref, head);
    BarGeometry g;
    g.width = ScreenWidth(ref);
    g.height = g.width * (static_cast<float>(vellum::ui::kHostCardHeight) /
                          static_cast<float>(vellum::ui::kHostCardWidth));
    g.pose = ref.pose;
    return g;
}

void SyncScreenSlots(const std::vector<qvdp::ScreenListEntry>& activeScreens, const XrContext& xr,
                     NetClient* net, const Params& params, const std::string& internalDir,
                     const char* imageDir, bool hasLastHead, const Vec3f& lastHead,
                     std::vector<std::unique_ptr<ScreenSlot>>* slots, int* activeScreenIndex) {
    // 1. 消えた画面の解放（screen 0 は残す）
    for (auto it = slots->begin(); it != slots->end();) {
        const uint32_t sid = (*it)->screenId;
        const bool stillPresent =
            sid == 0 || std::any_of(activeScreens.begin(), activeScreens.end(),
                                    [sid](const qvdp::ScreenListEntry& e) { return e.screenId == sid; });
        if (!stillPresent) {
            if ((*it)->layoutStore.dirty) {
                (*it)->layoutStore.Save();
            }
            if ((*it)->decoder.ready) {
                net->SetVideoDecoder(nullptr, 0, 0, sid);
                (*it)->decoder.decoder.Shutdown();
            }
            (*it)->viewer.Shutdown();
            it = slots->erase(it);
        } else {
            ++it;
        }
    }

    // 2. 追加・key 更新された画面の反映
    const std::string layoutsDir = internalDir.empty() ? "" : (internalDir + "/layouts");
    if (!layoutsDir.empty()) {
        mkdir(layoutsDir.c_str(), 0700);
    }

    for (const qvdp::ScreenListEntry& entry : activeScreens) {
        ScreenSlot* existing = nullptr;
        for (auto& s : *slots) {
            if (s->screenId == entry.screenId) {
                existing = s.get();
                break;
            }
        }
        if (existing != nullptr) {
            if (!entry.key.empty() && existing->key != entry.key && !layoutsDir.empty()) {
                if (existing->layoutStore.dirty) {
                    existing->layoutStore.Save();
                }
                existing->key = entry.key;
                const std::string newPath =
                    layoutsDir + "/" + vellum::ui::LayoutFileNameForKey(entry.key);
                existing->layoutStore.path = newPath;
                // モニタ固有の保存済み配置があれば読み込み直す（無ければ今の配置を保つ）
                ScreenLayout savedLayout = existing->layoutStore.layout;
                if (existing->layoutStore.LoadFrom(newPath, savedLayout)) {
                    existing->layoutStore.layout = savedLayout;
                    existing->layoutStore.placed = true;
                }
            }
            continue;
        }
        if (slots->size() >= static_cast<size_t>(qvdp::kMaxScreens)) {
            continue;
        }

        auto slot = std::make_unique<ScreenSlot>();
        slot->screenId = entry.screenId;
        slot->key = entry.key;
        slot->viewer.Init(xr.session, xr.maxSwapchainWidth, xr.maxSwapchainHeight);
        if (entry.screenId == 0) {
            slot->viewer.LoadImages(imageDir);
        }
        if (!layoutsDir.empty()) {
            if (!entry.key.empty()) {
                slot->layoutStore.path =
                    layoutsDir + "/" + vellum::ui::LayoutFileNameForKey(entry.key);
            } else if (entry.screenId == 0) {
                slot->layoutStore.path = internalDir + "/layout.txt";
            }
            if (entry.screenId == 0) {
                slot->layoutStore.fallbackPath = internalDir + "/layout.txt";
            }
        }

        const ScreenLayout defaults = LayoutFromParams(params);
        slot->layoutStore.Load(defaults);
        if (!slot->layoutStore.placed && !slots->empty()) {
            std::vector<ScreenLayout> currentLayouts;
            for (const auto& s : *slots) {
                if (s->layoutStore.placed) {
                    currentLayouts.push_back(s->layoutStore.layout);
                }
            }
            if (!currentLayouts.empty()) {
                const Vec3f headPos = hasLastHead ? lastHead : Vec3f{0.0f, 0.0f, 0.0f};
                const float mainAspect = (*slots)[0]->aspect;
                slot->layoutStore.layout = vellum::ui::ComputeAdjacentLayout(
                    currentLayouts, defaults, headPos, mainAspect, slot->aspect);
                slot->layoutStore.placed = true;
                slot->pendingAspectAutoSize = true;
                slot->layoutStore.MarkChanged();
            }
        }
        slots->push_back(std::move(slot));
    }

    if (*activeScreenIndex < 0 || *activeScreenIndex >= static_cast<int>(slots->size())) {
        *activeScreenIndex = 0;
    }
}

}  // namespace

void android_main(android_app* app) {
    JNIEnv* env = nullptr;
    if (app->activity->vm->AttachCurrentThread(&env, nullptr) != JNI_OK) {
        LOGE("AttachCurrentThread failed");
        ANativeActivity_finish(app->activity);
        return;
    }

    std::vector<std::unique_ptr<ScreenSlot>> slots;
    AppPauseContext pauseCtx{&slots};
    app->userData = &pauseCtx;
    app->onAppCmd = OnAppCmd;

    XrContext xr;
    ControllerInput controller;
    // net のコールバックが audioPlayer を参照するため、必ず net より先に宣言して長寿命にする
    AudioPlayer audioPlayer;
    NetClient net;
    SpatialDockOverlay dockOverlay;
    HostPickerOverlay hostPickerOverlay;
    CursorOverlay cursor;

    const std::string internalDir =
        app->activity->internalDataPath != nullptr ? app->activity->internalDataPath : "";
    if (!internalDir.empty()) {
        mkdir(internalDir.c_str(), 0700);
    }
    const std::string imageDirStr =
        app->activity->externalDataPath != nullptr
            ? (std::string(app->activity->externalDataPath) + "/images")
            : "";
    const char* imageDir = imageDirStr.empty() ? nullptr : imageDirStr.c_str();

    ConnectionStore connectionStore;
    if (!internalDir.empty()) {
        connectionStore.path = internalDir + "/connection.txt";
    }
    connectionStore.Load();
    Params params = ReadParams(connectionStore.Saved());
    connectionStore.Update(params);

    bool initialized = xr.Init(app);
    if (initialized) {
        audioPlayer.Init();
        net.SetAudioCallback([&audioPlayer](uint16_t /*seq*/, uint32_t sampleRate, uint8_t channels,
                                            const uint8_t* pcm, size_t len) {
            audioPlayer.PushPcm(sampleRate, channels, pcm, len);
        });
        net.Init(xr.maxSwapchainWidth, xr.maxSwapchainHeight, qvdp::kMaxScreens);
        controller.Init(xr.instance, xr.session, xr.hasHandTracking, xr.hasHandTrackingAim,
                        xr.hasHandInteraction);
        dockOverlay.Init(xr.session);
        hostPickerOverlay.Init(xr.session);
        cursor.Init(xr.session);
        xr.RequestRefreshRate(params.refresh);
    } else {
        LOGE("OpenXR initialization failed");
    }

    // 初期スロット（screen 0）を用意
    int activeScreenIndex = 0;
    if (initialized) {
        qvdp::ScreenListEntry primary;
        primary.screenId = 0;
        SyncScreenSlots({primary}, xr, &net, params, internalDir, imageDir, false, {}, &slots,
                        &activeScreenIndex);
        slots[0]->viewer.SetProbe(params.probe);
    }

    LanDiscovery lanDiscovery;
    LanEndpointSelector lanSelector;
    LanDiscoveryDecision lanDecision;
    if (initialized) {
        lanDiscovery.Init();
    }

    // UI 状態
    bool dockExpanded = false;
    bool hostsOpen = false;
    bool hostCardDismissed = false;
    bool prevShowHostCard = false;
    bool lanSearchActive = false;
    bool manualHostSelected = false;
    std::string lastSetpropHost = params.hostExplicit ? params.host : "";
    int lastSetpropPort = params.port;
    bool audioMuted = false;
    int64_t lastDockHoverMicros = 0;
    bool dockVisible = false;
    BarGeometry hostCardGeom{};
    bool hostCardPlaced = false;

    // コントローラー操作状態機械
    enum class InteractMode { kIdle, kGrabScreen, kTwoHandScreen, kDragDockSlider };
    InteractMode interactMode = InteractMode::kIdle;
    int interactHand = -1;
    uint32_t grabbedScreenId = 0;
    GrabState grabState;
    TwoHandGrabState twoHandState;
    vellum::ui::DockControl activeDockControl = vellum::ui::DockControl::kNone;
    BarGeometry lockedDockGeom;
    bool triggerDown[2] = {false, false};
    bool grabDown[2] = {false, false};
    bool hasHandAnchor[2] = {false, false};
    Vec3f handAnchorPos[2] = {};
    Vec3f handAnchorDir[2] = {};
    int64_t handLastMoveMicros[2] = {0, 0};

    size_t imageIndex =
        (initialized && !slots.empty()) ? WrapIndex(params.image, slots[0]->viewer.ImageCount()) : 0;

    auto nextParamsPoll = std::chrono::steady_clock::now() + kParamsPollInterval;
    XrSessionState previousSessionState = xr.sessionState;
    bool recenterRequested = !slots.empty() && !slots[0]->layoutStore.placed;
    Vec3f lastHead{};
    bool hasLastHead = false;
    XrTime lastDisplayTime = 0;

    bool finishRequested = false;
    if (!initialized) {
        ANativeActivity_finish(app->activity);
        finishRequested = true;
    }

    while (!app->destroyRequested) {
        for (;;) {
            const int timeoutMs =
                finishRequested ? -1 : (!xr.sessionRunning ? kIdlePollTimeoutMs : 0);
            android_poll_source* source = nullptr;
            const int id =
                ALooper_pollOnce(timeoutMs, nullptr, nullptr, reinterpret_cast<void**>(&source));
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
            ANativeActivity_finish(app->activity);
            finishRequested = true;
            continue;
        }
        if (xr.sessionState == XR_SESSION_STATE_FOCUSED &&
            previousSessionState != XR_SESSION_STATE_FOCUSED) {
            net.RequestFullResend();
        }
        previousSessionState = xr.sessionState;
        if (!xr.sessionRunning) {
            lanDiscovery.SetActive(false);
            audioPlayer.Shutdown();
            continue;
        }
        // セッション再開時は AAudio を起動し、デバイス抜き差しによる切断があれば再オープンする
        audioPlayer.Init();
        audioPlayer.PollRestart();

        const auto now = std::chrono::steady_clock::now();
        if (now >= nextParamsPoll) {
            nextParamsPoll = now + kParamsPollInterval;
            const Params latest = ReadParams(connectionStore.Saved());
            // 新たに setprop が変更されたときだけ手動選択を解除して setprop を優先する
            const std::string curSetpropHost = latest.hostExplicit ? latest.host : "";
            const bool setpropEndpointChanged =
                (latest.hostExplicit &&
                 (curSetpropHost != lastSetpropHost || latest.port != lastSetpropPort)) ||
                (latest.host.empty() && !params.host.empty());
            if (setpropEndpointChanged) {
                manualHostSelected = false;
                hostCardDismissed = false;
                lastSetpropHost = curSetpropHost;
                lastSetpropPort = latest.port;
                connectionStore.Update(latest);
            } else if (!manualHostSelected) {
                connectionStore.Update(latest);
            }

            if (latest != params) {
                if (latest.image != params.image && latest.host.empty() && !slots.empty()) {
                    imageIndex = WrapIndex(latest.image, slots[0]->viewer.ImageCount());
                }
                if (latest.recenter != params.recenter) {
                    recenterRequested = true;
                }
                if (!slots.empty() &&
                    ApplyParamChanges(params, latest, slots[0]->layoutStore.placed && hasLastHead,
                                      lastHead, &slots[0]->layoutStore.layout)) {
                    slots[0]->layoutStore.MarkChanged();
                }
                const std::string keptHost = params.host;
                const int keptPort = params.port;
                params = latest;
                if (manualHostSelected && !setpropEndpointChanged) {
                    params.host = keptHost;
                    params.port = keptPort;
                }
                xr.RequestRefreshRate(params.refresh);
                if (!slots.empty()) {
                    slots[0]->viewer.SetProbe(params.probe);
                }
            }

            // LAN 探索の更新（ホスト選択カード表示中は常時探索）
            LanDiscoveryInput lanIn;
            lanIn.hostExplicit = params.hostExplicit || manualHostSelected;
            lanIn.base = ConnectionEndpoint{params.host, params.port};
            lanIn.connected = net.ConnectedEndpoint(&lanIn.connectedTo.host, &lanIn.connectedTo.port);
            lanIn.hasReply = lanDiscovery.TakeReply(&lanIn.reply);
            lanIn.nowMs = NowMicros() / 1000;
            lanDecision = lanSelector.Update(lanIn);
            if (lanDecision.save) {
                connectionStore.SaveEndpoint(lanDecision.target);
            }
            lanSearchActive = (lanDecision.search || hostsOpen || prevShowHostCard) && net.Available();
            lanDiscovery.SetActive(lanSearchActive);
            if (!manualHostSelected) {
                net.SetEndpoint(lanDecision.target.host, lanDecision.target.port);
            }
        }

        const bool netMode = !params.host.empty() && net.Available();
        if (!netMode && net.Connected()) {
            net.SetEndpoint("", 0);
        }

        bool recenterButtonPressed = false;
        const int step = controller.PollImageStep(xr.sessionState, &recenterButtonPressed);
        if (!netMode && step != 0 && !slots.empty()) {
            imageIndex = WrapIndex(static_cast<long>(imageIndex) + step, slots[0]->viewer.ImageCount());
        }
        if (recenterButtonPressed) {
            recenterRequested = true;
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
            hostCardPlaced = false;
        }

        XrPosef headXr;
        const bool hasHead = xr.LocateHead(frameState.predictedDisplayTime, &headXr);
        const Posef headPose = FromXrPose(headXr);
        if (hasHead) {
            lastHead = headPose.position;
            hasLastHead = true;
        }

        // LocateHead 後に画面スロットとデコーダを同期（静止画モードへ戻った際のデコーダ/副画面解放もここで行う）
        if (netMode) {
            SyncScreenSlots(net.ActiveScreens(), xr, &net, params, internalDir, imageDir,
                            hasLastHead, lastHead, &slots, &activeScreenIndex);
            net.SetVideoEnabled(params.video != 0);
        } else {
            qvdp::ScreenListEntry primary;
            primary.screenId = 0;
            SyncScreenSlots({primary}, xr, &net, params, internalDir, imageDir, hasLastHead,
                            lastHead, &slots, &activeScreenIndex);
            activeScreenIndex = 0;
        }
        for (auto& slot : slots) {
            UpdateVideoDecoderForSlot(env, &net, params, netMode, slot.get());
        }

        if (recenterRequested && hasHead && !slots.empty()) {
            std::vector<ScreenLayout> arranged;
            std::vector<float> aspects;
            arranged.reserve(slots.size());
            aspects.reserve(slots.size());
            for (auto& s : slots) {
                arranged.push_back(s->layoutStore.layout);
                aspects.push_back(s->aspect);
            }
            vellum::ui::ArrangeScreensArc(&arranged, headPose, aspects, /*resetSecondarySize=*/false);
            for (size_t i = 0; i < slots.size(); ++i) {
                slots[i]->layoutStore.layout = arranged[i];
                slots[i]->layoutStore.placed = true;
                slots[i]->layoutStore.MarkChanged();
            }
            hostCardPlaced = false;
            recenterRequested = false;
        }

        const float dtSeconds =
            lastDisplayTime != 0
                ? std::clamp(static_cast<float>(frameState.predictedDisplayTime - lastDisplayTime) * 1e-9f,
                             0.0f, 0.1f)
                : 0.0f;
        lastDisplayTime = frameState.predictedDisplayTime;
        const int64_t nowMicros = NowMicros();

        // 各画面のフレーム準備
        bool anyScreenReady = false;
        for (size_t i = 0; i < slots.size(); ++i) {
            ScreenSlot& s = *slots[i];
            s.renderedThisFrame =
                frameState.shouldRender && s.layoutStore.placed &&
                (netMode ? s.viewer.PrepareNetFrame(&net, s.decoder.ready ? &s.decoder.decoder : nullptr,
                                                    params.srgb != 0, s.screenId)
                         : (i == 0 && s.viewer.PrepareFrame(imageIndex, params.srgb != 0)));
            if (s.renderedThisFrame && s.viewer.AspectRatio() > 0.0f) {
                s.aspect = s.viewer.AspectRatio();
                if (s.pendingAspectAutoSize && i > 0 && hasHead) {
                    s.pendingAspectAutoSize = false;
                    std::vector<ScreenLayout> existing;
                    for (size_t j = 0; j < i; ++j) {
                        if (slots[j]->layoutStore.placed) {
                            existing.push_back(slots[j]->layoutStore.layout);
                        }
                    }
                    if (!existing.empty()) {
                        s.layoutStore.layout = vellum::ui::ComputeAdjacentLayout(
                            existing, s.layoutStore.layout, headPose.position, slots[0]->aspect,
                            s.aspect);
                        s.layoutStore.MarkChanged();
                    }
                }
            }
            anyScreenReady = anyScreenReady || s.renderedThisFrame;
        }

        // 未接続かつ画面未表示のときは自動でホスト選択カードを出す（X で一時非表示可）
        const bool showHostCard =
            frameState.shouldRender && hasHead && netMode &&
            (hostsOpen || (!hostCardDismissed && !net.Connected() && !anyScreenReady));
        prevShowHostCard = showHostCard;
        if (showHostCard && !hostCardPlaced) {
            hostCardGeom = ComputeHostCardGeometry(headPose, 2.0f);
            hostCardPlaced = true;
        }

        // ホスト選択モデルの構築
        vellum::ui::HostPickerModel hostModel;
        if (showHostCard) {
            std::string curHost;
            int curPort = 0;
            const bool isConn = net.ConnectedEndpoint(&curHost, &curPort);
            hostModel.hosts.push_back({"USB Direct", "127.0.0.1", kDefaultPort,
                                       qvdp::kOsKindUnknown, true,
                                       isConn && curHost == "127.0.0.1" && curPort == kDefaultPort});
            for (const DiscoveredHost& dh : lanDiscovery.Hosts()) {
                hostModel.hosts.push_back({dh.name.empty() ? dh.host : dh.name, dh.host, dh.port,
                                           dh.osKind, false,
                                           isConn && curHost == dh.host && curPort == dh.port});
            }
            hostModel.searchingLan = lanSearchActive;
            const std::string err = net.LastError();
            hostModel.hasError = !err.empty() && !net.Connected();
            hostModel.statusLine =
                isConn ? ("Connected: " + curHost)
                       : (!err.empty() ? err
                                       : (lanSearchActive ? "Searching LAN for Win / Mac..."
                                                          : "Select a host to connect"));
        }

        // コントローラー / ハンドトラッキング入力とヒットテスト
        HandInput hands[2];
        bool handMenuPressed = false;
        if (hasHead) {
            controller.ReadHands(xr.localSpace, frameState.predictedDisplayTime, hands, &handMenuPressed);
        }
        if (handMenuPressed) {
            recenterRequested = true;
            hostCardPlaced = false;
        }

        CursorInfo cursors[2];
        vellum::ui::DockControl hoveredDock = vellum::ui::DockControl::kNone;
        int hoveredHostRow = vellum::ui::kHostCardHitNone;
        bool dockActivity = false;

        BarGeometry dockGeom;
        const bool hasActiveScreen =
            !slots.empty() && activeScreenIndex >= 0 &&
            activeScreenIndex < static_cast<int>(slots.size()) &&
            slots[static_cast<size_t>(activeScreenIndex)]->renderedThisFrame;
        if (hasActiveScreen) {
            const ScreenSlot& activeSlot = *slots[static_cast<size_t>(activeScreenIndex)];
            dockGeom = interactMode == InteractMode::kDragDockSlider
                           ? lockedDockGeom
                           : ComputeDockGeometry(activeSlot.layoutStore.layout, activeSlot.aspect,
                                                 dockExpanded);
        }

        // 両手の入力状態・移動検知を先に計算（両手ズーム＆移動の遷移を滑らかにするため）
        bool trigNow[2] = {false, false};
        bool trigPressed[2] = {false, false};
        bool grabNow[2] = {false, false};
        bool grabPressed[2] = {false, false};
        bool handMovedNow[2] = {false, false};
        bool handActiveRecently[2] = {false, false};
        Ray rays[2];
        for (int hand = 0; hand < 2; ++hand) {
            const bool prevTrig = triggerDown[hand];
            trigNow[hand] =
                hands[hand].active &&
                (prevTrig ? hands[hand].trigger > kTriggerRelease : hands[hand].trigger > kTriggerPress);
            trigPressed[hand] = !prevTrig && trigNow[hand];
            triggerDown[hand] = trigNow[hand];

            // 画面のつかみ＆両手ズームはトリガー・グリップ（squeeze）のどちらでも操作可能
            const float grabAxis = std::max(hands[hand].trigger, hands[hand].squeeze);
            const bool prevGrab = grabDown[hand];
            grabNow[hand] =
                hands[hand].active &&
                (prevGrab ? grabAxis > kTriggerRelease : grabAxis > kTriggerPress);
            grabPressed[hand] = !prevGrab && grabNow[hand];
            grabDown[hand] = grabNow[hand];

            if (!hands[hand].active) {
                hasHandAnchor[hand] = false;
                continue;
            }

            rays[hand] = MakeAimRay(hands[hand].aim);
            handMovedNow[hand] =
                trigPressed[hand] || trigNow[hand] || grabPressed[hand] || grabNow[hand] ||
                std::fabs(hands[hand].stickY) > kStickDeadzone;
            if (!hasHandAnchor[hand]) {
                hasHandAnchor[hand] = true;
                handAnchorPos[hand] = rays[hand].origin;
                handAnchorDir[hand] = rays[hand].direction;
                handLastMoveMicros[hand] = nowMicros;
                handMovedNow[hand] = true;
            } else {
                const float dx = rays[hand].origin.x - handAnchorPos[hand].x;
                const float dy = rays[hand].origin.y - handAnchorPos[hand].y;
                const float dz = rays[hand].origin.z - handAnchorPos[hand].z;
                const float dot = rays[hand].direction.x * handAnchorDir[hand].x +
                                  rays[hand].direction.y * handAnchorDir[hand].y +
                                  rays[hand].direction.z * handAnchorDir[hand].z;
                // 6mm 以上の移動または約 1.4° 以上の向き変化があれば操作中とみなす（机置き時の微小ノイズを無視）
                if (dx * dx + dy * dy + dz * dz > 0.006f * 0.006f || dot < 0.9997f) {
                    handAnchorPos[hand] = rays[hand].origin;
                    handAnchorDir[hand] = rays[hand].direction;
                    handMovedNow[hand] = true;
                }
            }
            if (handMovedNow[hand]) {
                handLastMoveMicros[hand] = nowMicros;
            }
            handActiveRecently[hand] =
                (nowMicros - handLastMoveMicros[hand]) < kDockHideAfterMicros;
        }

        auto findGrabbedSlot = [&]() -> ScreenSlot* {
            for (auto& s : slots) {
                if (s->screenId == grabbedScreenId) {
                    return s.get();
                }
            }
            return nullptr;
        };

        // 片手つかみ中にもう片方の手も握ったら両手ズーム＆移動へシームレス移行
        if (interactMode == InteractMode::kGrabScreen && hands[0].active && hands[1].active &&
            grabNow[0] && grabNow[1]) {
            if (ScreenSlot* gs = findGrabbedSlot()) {
                interactMode = InteractMode::kTwoHandScreen;
                interactHand = -1;
                twoHandState = BeginTwoHandGrab(hands[0].aim, hands[1].aim, gs->layoutStore.layout);
                dockActivity = true;
            } else {
                interactMode = InteractMode::kIdle;
                interactHand = -1;
            }
        }

        // 両手ズーム＆移動の継続処理
        if (interactMode == InteractMode::kTwoHandScreen) {
            ScreenSlot* gs = findGrabbedSlot();
            if (gs == nullptr) {
                interactMode = InteractMode::kIdle;
                interactHand = -1;
            } else if (hands[0].active && hands[1].active && grabNow[0] && grabNow[1]) {
                const float stick = std::fabs(hands[0].stickY) >= std::fabs(hands[1].stickY)
                                        ? hands[0].stickY
                                        : hands[1].stickY;
                float pushMeters = 0.0f;
                if (std::fabs(stick) > kStickDeadzone) {
                    const float pushSpeed = std::max(kPushSpeed, gs->layoutStore.layout.distance * 0.6f);
                    pushMeters = stick * pushSpeed * dtSeconds;
                }
                UpdateTwoHandGrab(&twoHandState, hands[0].aim, hands[1].aim, headPose.position,
                                  pushMeters, &gs->layoutStore.layout);
                gs->layoutStore.MarkChanged();
                dockActivity = true;
            } else if (hands[0].active && grabNow[0]) {
                // 右手を離したら左手単体のつかみへジャンプなしで戻す
                interactMode = InteractMode::kGrabScreen;
                interactHand = 0;
                grabState = BeginGrab(hands[0].aim, gs->layoutStore.layout.pose);
                dockActivity = true;
            } else if (hands[1].active && grabNow[1]) {
                // 左手を離したら右手単体のつかみへジャンプなしで戻す
                interactMode = InteractMode::kGrabScreen;
                interactHand = 1;
                grabState = BeginGrab(hands[1].aim, gs->layoutStore.layout.pose);
                dockActivity = true;
            } else {
                interactMode = InteractMode::kIdle;
                interactHand = -1;
            }
        }

        for (int hand = 0; hand < 2 && interactMode != InteractMode::kTwoHandScreen; ++hand) {
            if (!hands[hand].active) {
                if (interactHand == hand) {
                    interactMode = InteractMode::kIdle;
                    interactHand = -1;
                    activeDockControl = vellum::ui::DockControl::kNone;
                }
                continue;
            }

            const Ray& ray = rays[hand];

            // ドラッグ継続処理
            if (interactHand == hand) {
                const bool dragReleased = interactMode == InteractMode::kGrabScreen
                                              ? !grabNow[hand]
                                              : !trigNow[hand];
                if (dragReleased) {
                    interactMode = InteractMode::kIdle;
                    interactHand = -1;
                    activeDockControl = vellum::ui::DockControl::kNone;
                } else if (interactMode == InteractMode::kGrabScreen) {
                    ScreenSlot* gs = findGrabbedSlot();
                    if (gs == nullptr) {
                        interactMode = InteractMode::kIdle;
                        interactHand = -1;
                    } else {
                        if (std::fabs(hands[hand].stickY) > kStickDeadzone) {
                            const float pushSpeed =
                                std::max(kPushSpeed, gs->layoutStore.layout.distance * 0.6f);
                            const float push = hands[hand].stickY * pushSpeed * dtSeconds;
                            PushGrab(&grabState, hands[hand].aim, headPose.position, push);
                        }
                        gs->layoutStore.layout.pose = GrabbedScreenPose(grabState, hands[hand].aim);
                        const Vec3f d{gs->layoutStore.layout.pose.position.x - headPose.position.x,
                                      gs->layoutStore.layout.pose.position.y - headPose.position.y,
                                      gs->layoutStore.layout.pose.position.z - headPose.position.z};
                        gs->layoutStore.layout.distance = std::clamp(
                            std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z), kMinDistance, kMaxDistance);
                        gs->layoutStore.MarkChanged();
                        dockActivity = true;
                    }
                } else if (interactMode == InteractMode::kDragDockSlider && hasActiveScreen) {
                    const RayHit h =
                        HitQuad(lockedDockGeom.pose, lockedDockGeom.width, lockedDockGeom.height, ray, false);
                    if (h.hit) {
                        float u = 0.0f, v = 0.0f;
                        BarUv(lockedDockGeom, h.x, h.y, &u, &v);
                        const float frac = vellum::ui::DockSliderFractionFromU(u);
                        ScreenSlot& as = *slots[static_cast<size_t>(activeScreenIndex)];
                        BarControl bc = BarControl::kCurve;
                        if (activeDockControl == vellum::ui::DockControl::kSliderSize) bc = BarControl::kSize;
                        if (activeDockControl == vellum::ui::DockControl::kSliderDistance) bc = BarControl::kDistance;
                        const float val = vellum::ui::DockSliderValueFromFraction(activeDockControl, frac);
                        ApplySliderValue(bc, val, headPose.position, &as.layoutStore.layout);
                        as.layoutStore.MarkChanged();
                        cursors[hand] = {true, h.point, h.facing, h.t, true};
                    }
                    dockActivity = true;
                }
                continue;
            }

            // 片手で操作中はもう片方の手で別の操作を開始させない
            const bool canStartAction = trigPressed[hand] && interactMode == InteractMode::kIdle;
            const bool canStartGrab = grabPressed[hand] && interactMode == InteractMode::kIdle;

            // 1. Host Picker Card ヒットテスト（最優先）
            if (showHostCard) {
                const RayHit hh =
                    HitQuad(hostCardGeom.pose, hostCardGeom.width, hostCardGeom.height, ray, true);
                if (hh.hit) {
                    float u = 0.0f, v = 0.0f;
                    BarUv(hostCardGeom, hh.x, hh.y, &u, &v);
                    const int hitRow = vellum::ui::HostPickerHitTest(hostModel, u, v);
                    if (hitRow != vellum::ui::kHostCardHitNone) {
                        hoveredHostRow = hitRow;
                    }
                    cursors[hand] = {true, hh.point, hh.facing, hh.t, trigNow[hand]};
                    if (canStartAction) {
                        if (hitRow == vellum::ui::kHostCardHitRecenter) {
                            recenterRequested = true;
                            hostCardPlaced = false;
                        } else if (hitRow == vellum::ui::kHostCardHitClose) {
                            hostsOpen = false;
                            hostCardDismissed = true;
                        } else if (hitRow >= 0 && hitRow < static_cast<int>(hostModel.hosts.size())) {
                            const vellum::ui::HostItem& chosen = hostModel.hosts[static_cast<size_t>(hitRow)];
                            manualHostSelected = true;
                            hostCardDismissed = false;
                            params.host = chosen.address;
                            params.port = chosen.port;
                            connectionStore.SaveEndpoint({chosen.address, chosen.port});
                            net.SetEndpoint(chosen.address, chosen.port);
                            hostsOpen = false;
                            LOGI("host picker selected: %s (%s:%d)", chosen.label.c_str(),
                                 chosen.address.c_str(), chosen.port);
                        }
                    }
                    continue;
                }
            }

            // 2. Unified Floating Dock ヒットテスト
            if (hasActiveScreen) {
                const RayHit dh = HitQuad(dockGeom.pose, dockGeom.width, dockGeom.height, ray, true);
                if (dh.hit) {
                    if (handMovedNow[hand]) {
                        dockActivity = true;
                    }
                    if (!dockVisible) {
                        // 非表示中にドック領域へコントローラーを動かしたら呼び出すだけ（誤クリック防止）
                        continue;
                    }
                    float u = 0.0f, v = 0.0f;
                    BarUv(dockGeom, dh.x, dh.y, &u, &v);
                    vellum::ui::DockModel hitModel;
                    hitModel.screenCount = static_cast<int>(slots.size());
                    hitModel.adjustExpanded = dockExpanded;
                    float sliderFrac = 0.0f;
                    const vellum::ui::DockControl ctrl =
                        vellum::ui::DockHitTest(hitModel, u, v, &sliderFrac);
                    if (ctrl != vellum::ui::DockControl::kNone) {
                        hoveredDock = ctrl;
                    }
                    if (handActiveRecently[hand]) {
                        cursors[hand] = {true, dh.point, dh.facing, dh.t, trigNow[hand]};
                    }
                    if (canStartAction && ctrl != vellum::ui::DockControl::kNone) {
                        ScreenSlot& as = *slots[static_cast<size_t>(activeScreenIndex)];
                        switch (ctrl) {
                            case vellum::ui::DockControl::kScreen0:
                                if (!slots.empty() && slots[0]->renderedThisFrame) activeScreenIndex = 0;
                                break;
                            case vellum::ui::DockControl::kScreen1:
                                if (slots.size() > 1 && slots[1]->renderedThisFrame) activeScreenIndex = 1;
                                break;
                            case vellum::ui::DockControl::kScreen2:
                                if (slots.size() > 2 && slots[2]->renderedThisFrame) activeScreenIndex = 2;
                                break;
                            case vellum::ui::DockControl::kAlignArc: {
                                std::vector<ScreenLayout> arranged;
                                std::vector<float> aspects;
                                arranged.reserve(slots.size());
                                aspects.reserve(slots.size());
                                for (auto& s : slots) {
                                    arranged.push_back(s->layoutStore.layout);
                                    aspects.push_back(s->aspect);
                                }
                                vellum::ui::ArrangeScreensArc(&arranged, headPose, aspects,
                                                              /*resetSecondarySize=*/true);
                                for (size_t i = 0; i < slots.size(); ++i) {
                                    slots[i]->layoutStore.layout = arranged[i];
                                    slots[i]->layoutStore.placed = true;
                                    slots[i]->pendingAspectAutoSize = false;
                                    slots[i]->layoutStore.MarkChanged();
                                }
                                break;
                            }
                            case vellum::ui::DockControl::kRecenter:
                                recenterRequested = true;
                                break;
                            case vellum::ui::DockControl::kToggleAdjust:
                                dockExpanded = !dockExpanded;
                                break;
                            case vellum::ui::DockControl::kToggleAudioMute:
                                audioMuted = !audioMuted;
                                audioPlayer.SetMuted(audioMuted);
                                break;
                            case vellum::ui::DockControl::kToggleHosts:
                                hostsOpen = !hostsOpen;
                                if (hostsOpen) {
                                    hostCardDismissed = false;
                                    hostCardPlaced = false;
                                }
                                break;
                            case vellum::ui::DockControl::kToggleSharpen:
                                as.layoutStore.layout.sharpen = !as.layoutStore.layout.sharpen;
                                as.layoutStore.MarkChanged();
                                break;
                            case vellum::ui::DockControl::kSliderCurve:
                            case vellum::ui::DockControl::kSliderSize:
                            case vellum::ui::DockControl::kSliderDistance: {
                                interactMode = InteractMode::kDragDockSlider;
                                interactHand = hand;
                                activeDockControl = ctrl;
                                lockedDockGeom = dockGeom;
                                BarControl bc = BarControl::kCurve;
                                if (ctrl == vellum::ui::DockControl::kSliderSize) bc = BarControl::kSize;
                                if (ctrl == vellum::ui::DockControl::kSliderDistance) bc = BarControl::kDistance;
                                const float val =
                                    vellum::ui::DockSliderValueFromFraction(ctrl, sliderFrac);
                                ApplySliderValue(bc, val, headPose.position, &as.layoutStore.layout);
                                as.layoutStore.MarkChanged();
                                break;
                            }
                            case vellum::ui::DockControl::kNone:
                                break;
                        }
                    }
                    continue;
                }
            }

            // 3. 画面（最大 3 枚）の最も近い当たりを判定
            int bestIdx = -1;
            RayHit bestHit;
            for (size_t i = 0; i < slots.size(); ++i) {
                if (!slots[i]->renderedThisFrame) continue;
                const LayerShape shape =
                    ComputeLayerShape(slots[i]->layoutStore.layout, slots[i]->aspect, xr.hasCylinder);
                const RayHit sh = HitScreen(shape, ray);
                if (sh.hit && (!bestHit.hit || sh.t < bestHit.t)) {
                    bestHit = sh;
                    bestIdx = static_cast<int>(i);
                }
            }
            if (bestIdx >= 0) {
                if (handMovedNow[hand]) {
                    dockActivity = true;
                }
                if (handActiveRecently[hand]) {
                    cursors[hand] = {true, bestHit.point, bestHit.facing, bestHit.t,
                                     trigNow[hand] || grabNow[hand]};
                }
                if (canStartGrab) {
                    dockActivity = true;
                    activeScreenIndex = bestIdx;
                    grabbedScreenId = slots[static_cast<size_t>(bestIdx)]->screenId;
                    if (hands[0].active && hands[1].active && grabNow[0] && grabNow[1]) {
                        // 両手同時に握った場合は即座に両手ズーム＆移動へ
                        interactMode = InteractMode::kTwoHandScreen;
                        interactHand = -1;
                        twoHandState = BeginTwoHandGrab(
                            hands[0].aim, hands[1].aim,
                            slots[static_cast<size_t>(bestIdx)]->layoutStore.layout);
                    } else {
                        interactMode = InteractMode::kGrabScreen;
                        interactHand = hand;
                        grabState = BeginGrab(hands[hand].aim,
                                              slots[static_cast<size_t>(bestIdx)]->layoutStore.layout.pose);
                    }
                }
            }
        }

        // 操作後の最新状態に合わせてドックのジオメトリを再計算（Adjust トグル時の縦横比ずれを防ぐ）
        const bool renderActiveScreen =
            !slots.empty() && activeScreenIndex >= 0 &&
            activeScreenIndex < static_cast<int>(slots.size()) &&
            slots[static_cast<size_t>(activeScreenIndex)]->renderedThisFrame;
        if (renderActiveScreen) {
            const ScreenSlot& activeSlot = *slots[static_cast<size_t>(activeScreenIndex)];
            dockGeom = interactMode == InteractMode::kDragDockSlider
                           ? lockedDockGeom
                           : ComputeDockGeometry(activeSlot.layoutStore.layout, activeSlot.aspect,
                                                 dockExpanded);
        }

        if (dockActivity || interactMode != InteractMode::kIdle || hostsOpen) {
            lastDockHoverMicros = nowMicros;
            dockVisible = true;
        } else if (dockVisible) {
            const int64_t hideTimeout =
                dockExpanded ? kDockExpandedHideAfterMicros : kDockHideAfterMicros;
            if (nowMicros - lastDockHoverMicros >= hideTimeout) {
                dockVisible = false;
                dockExpanded = false;
            }
        }

        for (auto& s : slots) {
            s->layoutStore.SaveIfDue();
        }

        // レイヤー組み立て（遠い画面から順に並べて前後関係の逆転を防ぐ）
        const XrCompositionLayerBaseHeader* layers[8];
        uint32_t layerCount = 0;

        std::vector<ScreenSlot*> drawOrder;
        drawOrder.reserve(slots.size());
        for (auto& s : slots) {
            if (s->renderedThisFrame) {
                drawOrder.push_back(s.get());
            }
        }
        std::sort(drawOrder.begin(), drawOrder.end(), [&](const ScreenSlot* a, const ScreenSlot* b) {
            auto distSq = [&](const ScreenSlot* s) {
                const Vec3f& p = s->layoutStore.layout.pose.position;
                const float dx = p.x - headPose.position.x;
                const float dy = p.y - headPose.position.y;
                const float dz = p.z - headPose.position.z;
                return dx * dx + dy * dy + dz * dz;
            };
            return distSq(a) > distSq(b);  // 遠いものを先に提出（後ろ）
        });

        for (ScreenSlot* s : drawOrder) {
            const LayerShape shape =
                ComputeLayerShape(s->layoutStore.layout, s->aspect, xr.hasCylinder);
            LayerOptions options;
            options.useCylinder = shape.cylinder;
            options.pose = ToXrPose(shape.pose);
            options.centralAngleRad = shape.centralAngle;
            options.radius = shape.radius;
            options.quadWidth = shape.width;
            options.useLayerSettings = xr.hasLayerSettings;
            options.qualityFlags = (s->layoutStore.layout.sharpen ? 0x1 : 0) | (params.flags & 0x2);
            const XrCompositionLayerBaseHeader* l = s->viewer.BuildLayer(xr.localSpace, options);
            if (l != nullptr && layerCount < 8) {
                layers[layerCount++] = l;
            }
        }

        if (renderActiveScreen && dockVisible) {
            const ScreenSlot& as = *slots[static_cast<size_t>(activeScreenIndex)];
            vellum::ui::DockModel dockModel;
            dockModel.screenCount = static_cast<int>(slots.size());
            dockModel.activeScreenIndex = activeScreenIndex;
            dockModel.adjustExpanded = dockExpanded;
            dockModel.hostsOpen = hostsOpen;
            dockModel.audioMuted = audioMuted;
            dockModel.connected = net.Connected();
            dockModel.videoActive = as.viewer.NetVideoActive();
            dockModel.hasError = !net.LastError().empty() && !net.Connected();
            dockModel.activeLayout = as.layoutStore.layout;
            dockModel.hovered = hoveredDock;
            dockModel.active = activeDockControl;
            dockOverlay.SetModel(dockModel);
            if (dockOverlay.PrepareFrame() && layerCount < 8) {
                layers[layerCount++] = dockOverlay.BuildLayer(xr.localSpace, dockGeom);
            }
        }

        if (showHostCard) {
            hostModel.hoveredRow = hoveredHostRow;
            hostPickerOverlay.SetModel(hostModel);
            if (hostPickerOverlay.PrepareFrame() && layerCount < 8) {
                layers[layerCount++] = hostPickerOverlay.BuildLayer(xr.localSpace, hostCardGeom);
            }
        }

        const bool needNormalCursor =
            (cursors[0].visible && !cursors[0].pressed) || (cursors[1].visible && !cursors[1].pressed);
        const bool needPressedCursor =
            (cursors[0].visible && cursors[0].pressed) || (cursors[1].visible && cursors[1].pressed);
        if ((needNormalCursor || needPressedCursor) &&
            cursor.PrepareFrame(needNormalCursor, needPressedCursor)) {
            for (int hand = 0; hand < 2; ++hand) {
                if (cursors[hand].visible && layerCount < 8) {
                    const XrCompositionLayerBaseHeader* cl =
                        cursor.BuildLayer(hand, xr.localSpace, cursors[hand]);
                    if (cl != nullptr) {
                        layers[layerCount++] = cl;
                    }
                }
            }
        }

        XrFrameEndInfo endInfo{XR_TYPE_FRAME_END_INFO};
        endInfo.displayTime = frameState.predictedDisplayTime;
        endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        endInfo.layerCount = layerCount;
        endInfo.layers = layerCount > 0 ? layers : nullptr;
        const bool ended = XrCheck(xr.instance, xrEndFrame(xr.session, &endInfo), "xrEndFrame");

        if (netMode && !slots.empty()) {
            const int64_t endMicros = NowMicros();
            int64_t displayMicros = 0;
            const bool hasDisplay =
                xr.ToMonotonicMicros(frameState.predictedDisplayTime, &displayMicros);
            for (auto& s : slots) {
                s->viewer.ReportNetLatency(&net, ended && s->renderedThisFrame, endMicros,
                                           hasDisplay, displayMicros);
            }
            net.ReportDisplayPeriod(frameState.predictedDisplayPeriod);
        }
    }

    lanDiscovery.Shutdown();
    net.Shutdown();
    audioPlayer.Shutdown();
    for (auto& s : slots) {
        if (s->decoder.ready) {
            s->decoder.decoder.Shutdown();
        }
        if (s->layoutStore.dirty) {
            s->layoutStore.Save();
        }
        s->viewer.Shutdown();
    }
    slots.clear();
    app->userData = nullptr;
    controller.Shutdown();
    cursor.Shutdown();
    hostPickerOverlay.Shutdown();
    dockOverlay.Shutdown();
    xr.Shutdown();
    app->activity->vm->DetachCurrentThread();
}
