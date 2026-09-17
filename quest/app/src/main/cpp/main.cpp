#include <android_native_app_glue.h>

#include <chrono>
#include <string>

#include "layer_viewer.h"
#include "log.h"
#include "params.h"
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

// 負の値も含めて [0, count) に折り返す
size_t WrapIndex(long value, size_t count) {
    const long n = static_cast<long>(count);
    return static_cast<size_t>(((value % n) + n) % n);
}

// 比較記録用に、現在の全状態を 1 行で出す
void LogState(const char* reason, const Params& params, size_t imageIndex, const LayerViewer& viewer,
              const XrContext& xr) {
    const bool cylinder = xr.hasCylinder && params.quad == 0;
    LOGI("state(%s): image=%zu/%zu \"%s\" %dx%d angle=%.1f radius=%.2f srgb=%d flags=0x%x"
         "[sharpen=%d supersample=%d settings_ext=%d] layer=%s recenter=%s",
         reason, imageIndex, viewer.ImageCount(), viewer.ImageName(imageIndex).c_str(),
         viewer.ImageWidth(imageIndex), viewer.ImageHeight(imageIndex), params.angleDeg, params.radius,
         params.srgb, params.flags, (params.flags & 0x1) ? 1 : 0, (params.flags & 0x2) ? 1 : 0,
         xr.hasLayerSettings ? 1 : 0, cylinder ? "cylinder" : "quad", params.recenter.c_str());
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

    bool initialized = xr.Init(app);
    if (initialized) {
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
    } else {
        LOGE("OpenXR initialization failed");
    }

    Params params = ReadParams();
    size_t imageIndex = initialized ? WrapIndex(params.image, viewer.ImageCount()) : 0;
    if (initialized) {
        LogState("start", params, imageIndex, viewer, xr);
    }
    auto nextParamsPoll = std::chrono::steady_clock::now() + kParamsPollInterval;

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
                if (latest.image != params.image) {
                    // setprop 側で image が変わったら、コントローラーで送った位置より優先する
                    imageIndex = WrapIndex(latest.image, viewer.ImageCount());
                }
                if (latest.recenter != params.recenter) {
                    recenterRequested = true;
                }
                params = latest;
                stateChanged = true;
            }
        }

        // コントローラー A/B による画像送り
        const int step = controller.PollImageStep(xr.sessionState);
        if (step != 0) {
            imageIndex = WrapIndex(static_cast<long>(imageIndex) + step, viewer.ImageCount());
            stateChanged = true;
        }
        if (stateChanged) {
            LogState("changed", params, imageIndex, viewer, xr);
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
                center = MakeYawOnlyPose(head, &yawDeg);
                hasCenter = true;
                recenterRequested = false;
                LOGI("recenter: position=(%.3f, %.3f, %.3f) yaw=%.1fdeg", center.position.x, center.position.y,
                     center.position.z, yawDeg);
            }
        }

        const XrCompositionLayerBaseHeader* layer = nullptr;
        if (frameState.shouldRender && hasCenter && viewer.PrepareFrame(imageIndex, params.srgb != 0)) {
            LayerOptions options;
            options.useCylinder = xr.hasCylinder && params.quad == 0;
            options.centralAngleRad = params.angleDeg * kDegToRad;
            options.radius = params.radius;
            options.useLayerSettings = xr.hasLayerSettings;
            options.qualityFlags = params.flags;
            layer = viewer.BuildLayer(xr.localSpace, center, options);
        }

        // アイバッファ（projection layer）は出さず、画像のレイヤー 1 枚だけを提出する
        XrFrameEndInfo endInfo{XR_TYPE_FRAME_END_INFO};
        endInfo.displayTime = frameState.predictedDisplayTime;
        endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        endInfo.layerCount = (layer != nullptr) ? 1 : 0;
        endInfo.layers = (layer != nullptr) ? &layer : nullptr;
        XrCheck(xr.instance, xrEndFrame(xr.session, &endInfo), "xrEndFrame");
    }

    controller.Shutdown();
    viewer.Shutdown();
    xr.Shutdown();
    app->activity->vm->DetachCurrentThread();
}
