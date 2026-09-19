#include <android_native_app_glue.h>

#include <chrono>
#include <string>

#include "hud_overlay.h"
#include "layer_viewer.h"
#include "log.h"
#include "net_client.h"
#include "params.h"
#include "status_hud.h"
#include "video_decoder.h"
#include "xr_context.h"

namespace {

constexpr float kDegToRad = 3.14159265358979f / 180.0f;
constexpr auto kParamsPollInterval = std::chrono::milliseconds(500);
// セッション停止中（READY 待ちや pause 中）に OpenXR イベントを取りこぼさないためのポーリング間隔
constexpr int kIdlePollTimeoutMs = 100;

// 表示の開始・停止は OpenXR のセッション状態で制御するので、Android 側のライフサイクルはログだけ残す
void OnAppCmd(android_app* /*app*/, int32_t cmd) {
    switch (cmd) {
        case APP_CMD_RESUME:
            LOGI("APP_CMD_RESUME");
            break;
        case APP_CMD_PAUSE:
            LOGI("APP_CMD_PAUSE");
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

// 接続状態の表示（HUD）用。net / viewer の既存の情報から入力を組み立てる（docs/tasks.md フェーズ7）
HudInput MakeHudInput(const Params& params, NetClient& net, const LayerViewer& viewer) {
    HudInput input;
    input.hostConfigured = !params.host.empty();
    input.host = params.host;
    input.port = params.port;
    input.connected = net.Connected();
    qvdp::ScreenConfig config;
    const bool hasConfig = net.Connected() && net.GetConfig(&config);
    input.receivingVideo = hasConfig && viewer.NetVideoActive();
    input.receivingTiles = hasConfig && !viewer.NetVideoActive();
    input.lastError = net.LastError();
    return input;
}

// 比較記録用に、現在の全状態を 1 行で出す
void LogState(const char* reason, const Params& params, size_t imageIndex, const LayerViewer& viewer,
              const XrContext& xr, const NetClient& net) {
    const bool cylinder = xr.hasCylinder && params.quad == 0;
    LOGI("state(%s): image=%zu/%zu \"%s\" %dx%d angle=%.1f radius=%.2f srgb=%d flags=0x%x"
         "[sharpen=%d supersample=%d settings_ext=%d] layer=%s recenter=%s "
         "refresh=%d(%.1fHz) net=%s(%s:%d) tiles=%llu resend=%llu connect_attempts=%llu",
         reason, imageIndex, viewer.ImageCount(), viewer.ImageName(imageIndex).c_str(),
         viewer.ImageWidth(imageIndex), viewer.ImageHeight(imageIndex), params.angleDeg, params.radius,
         params.srgb, params.flags, (params.flags & 0x1) ? 1 : 0, (params.flags & 0x2) ? 1 : 0,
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

    app->onAppCmd = OnAppCmd;

    XrContext xr;
    LayerViewer viewer;
    ControllerInput controller;
    NetClient net;
    VideoDecoderState videoDecoderState;
    HudOverlay hud;
    HudTracker hudTracker;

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
    } else {
        LOGE("OpenXR initialization failed");
    }

    Params params = ReadParams();
    size_t imageIndex = initialized ? WrapIndex(params.image, viewer.ImageCount()) : 0;
    if (initialized) {
        net.SetEndpoint(params.host, params.port);
        xr.RequestRefreshRate(params.refresh);
        viewer.SetProbe(params.probe);
        LogState("start", params, imageIndex, viewer, xr, net);
        hud.SetState(hudTracker.Update(MakeHudInput(params, net, viewer), NowMicros()));
    }
    auto nextParamsPoll = std::chrono::steady_clock::now() + kParamsPollInterval;

    // アプリ復帰（FOCUSED 復帰）で count=0 の resend_req を送るための直前の状態
    XrSessionState previousSessionState = xr.sessionState;

    // シリンダーの中心 pose（LOCAL space）。最初に頭部 pose が取れたときと再センタリング要求時に更新する
    XrPosef center{};
    bool hasCenter = false;
    bool recenterRequested = true;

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
            continue;
        }

        // setprop の反映（500ms 毎）
        bool stateChanged = false;
        const auto now = std::chrono::steady_clock::now();
        if (now >= nextParamsPoll) {
            nextParamsPoll = now + kParamsPollInterval;
            const Params latest = ReadParams();
            if (latest != params) {
                // ネットワークモードでは表示内容が受信側で決まるので、画像切替は受け付けない
                if (latest.image != params.image && latest.host.empty()) {
                    // setprop 側で image が変わったら、コントローラーで送った位置より優先する
                    imageIndex = WrapIndex(latest.image, viewer.ImageCount());
                }
                if (latest.recenter != params.recenter) {
                    recenterRequested = true;
                }
                params = latest;
                net.SetEndpoint(params.host, params.port);
                xr.RequestRefreshRate(params.refresh);
                viewer.SetProbe(params.probe);
                stateChanged = true;
            }
            // 接続状態の表示（HUD）。3 秒での非表示判定があるので、params が変わっていなくても毎回呼ぶ
            hud.SetState(hudTracker.Update(MakeHudInput(params, net, viewer), NowMicros()));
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
            LogState("changed", params, imageIndex, viewer, xr, net);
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
        if (recenterRequested) {
            XrPosef head;
            if (xr.LocateHead(frameState.predictedDisplayTime, &head)) {
                float yawDeg = 0.0f;
                float pitchDeg = 0.0f;
                center = MakeYawPitchPose(head, &yawDeg, &pitchDeg);
                hasCenter = true;
                recenterRequested = false;
                LOGI("recenter: position=(%.3f, %.3f, %.3f) yaw=%.1fdeg pitch=%.1fdeg", center.position.x,
                     center.position.y, center.position.z, yawDeg, pitchDeg);
            }
        }

        const XrCompositionLayerBaseHeader* layer = nullptr;
        const bool ready =
            frameState.shouldRender && hasCenter &&
            (netMode ? viewer.PrepareNetFrame(&net, videoDecoderState.ready ? &videoDecoderState.decoder
                                                                            : nullptr,
                                              params.srgb != 0)
                     : viewer.PrepareFrame(imageIndex, params.srgb != 0));
        if (ready) {
            LayerOptions options;
            options.useCylinder = xr.hasCylinder && params.quad == 0;
            options.centralAngleRad = params.angleDeg * kDegToRad;
            options.radius = params.radius;
            options.useLayerSettings = xr.hasLayerSettings;
            options.qualityFlags = params.flags;
            layer = viewer.BuildLayer(xr.localSpace, center, options);
        }

        // 接続状態の表示（HUD）。3 秒で非表示になった後や静止画モードでは PrepareFrame 自体を呼ばない
        // （Visible() が false）ので、毎フレーム描き直したりアップロードし直したりはしない
        const XrCompositionLayerBaseHeader* hudLayer = nullptr;
        if (frameState.shouldRender && hasCenter && hud.PrepareFrame()) {
            hudLayer = hud.BuildLayer(xr.localSpace, center, params.radius,
                                     layer != nullptr ? viewer.LastHalfHeightRad() : 0.0f);
        }

        // アイバッファ（projection layer）は出さない
        const XrCompositionLayerBaseHeader* layers[2];
        uint32_t layerCount = 0;
        if (layer != nullptr) {
            layers[layerCount++] = layer;
        }
        if (hudLayer != nullptr) {
            layers[layerCount++] = hudLayer;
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
    net.Shutdown();
    if (videoDecoderState.ready) {
        videoDecoderState.decoder.Shutdown();
    }
    controller.Shutdown();
    hud.Shutdown();
    viewer.Shutdown();
    xr.Shutdown();
    app->activity->vm->DetachCurrentThread();
}
