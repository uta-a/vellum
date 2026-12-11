#include "xr_context.h"

#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <android_native_app_glue.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "display_timing.h"
#include "log.h"

namespace {

const char* SessionStateName(XrSessionState state) {
    switch (state) {
        case XR_SESSION_STATE_IDLE: return "IDLE";
        case XR_SESSION_STATE_READY: return "READY";
        case XR_SESSION_STATE_SYNCHRONIZED: return "SYNCHRONIZED";
        case XR_SESSION_STATE_VISIBLE: return "VISIBLE";
        case XR_SESSION_STATE_FOCUSED: return "FOCUSED";
        case XR_SESSION_STATE_STOPPING: return "STOPPING";
        case XR_SESSION_STATE_LOSS_PENDING: return "LOSS_PENDING";
        case XR_SESSION_STATE_EXITING: return "EXITING";
        default: return "UNKNOWN";
    }
}

const XrPosef kIdentityPose = {{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};

// Khronos ローダーの .so は拡張関数をエクスポートしないため、xrGetInstanceProcAddr で取得する
template <typename Fn>
bool GetInstanceProc(XrInstance instance, const char* name, Fn* fn) {
    *fn = nullptr;
    return XrCheck(instance, xrGetInstanceProcAddr(instance, name, reinterpret_cast<PFN_xrVoidFunction*>(fn)),
                   name) &&
           *fn != nullptr;
}

}  // namespace

bool XrCheck(XrInstance instance, XrResult result, const char* what) {
    if (XR_SUCCEEDED(result)) {
        return true;
    }
    char name[XR_MAX_RESULT_STRING_SIZE] = {};
    if (instance == XR_NULL_HANDLE || XR_FAILED(xrResultToString(instance, result, name))) {
        snprintf(name, sizeof(name), "%d", static_cast<int>(result));
    }
    LOGE("%s failed: %s", what, name);
    return false;
}

bool XrContext::Init(android_app* app) {
    if (!(InitLoader(app) && CreateInstance(app) && InitSystem() && InitEgl() && CreateSession())) {
        return false;
    }
    InitOptionalExtensions();
    return true;
}

bool XrContext::InitLoader(android_app* app) {
    // Android では instance 生成前に JavaVM と Context をローダーへ渡す必要がある（XR_KHR_loader_init_android）
    PFN_xrInitializeLoaderKHR initializeLoader = nullptr;
    if (!XrCheck(XR_NULL_HANDLE,
                 xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR",
                                       reinterpret_cast<PFN_xrVoidFunction*>(&initializeLoader)),
                 "xrGetInstanceProcAddr(xrInitializeLoaderKHR)") ||
        initializeLoader == nullptr) {
        return false;
    }

    XrLoaderInitInfoAndroidKHR loaderInfo{XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR};
    loaderInfo.applicationVM = app->activity->vm;
    loaderInfo.applicationContext = app->activity->clazz;
    return XrCheck(XR_NULL_HANDLE,
                   initializeLoader(reinterpret_cast<const XrLoaderInitInfoBaseHeaderKHR*>(&loaderInfo)),
                   "xrInitializeLoaderKHR");
}

bool XrContext::CreateInstance(android_app* app) {
    uint32_t count = 0;
    if (!XrCheck(XR_NULL_HANDLE, xrEnumerateInstanceExtensionProperties(nullptr, 0, &count, nullptr),
                 "xrEnumerateInstanceExtensionProperties")) {
        return false;
    }
    std::vector<XrExtensionProperties> available(count, XrExtensionProperties{XR_TYPE_EXTENSION_PROPERTIES});
    if (!XrCheck(XR_NULL_HANDLE,
                 xrEnumerateInstanceExtensionProperties(nullptr, count, &count, available.data()),
                 "xrEnumerateInstanceExtensionProperties")) {
        return false;
    }

    auto supported = [&](const char* name) {
        for (const XrExtensionProperties& ext : available) {
            if (strcmp(ext.extensionName, name) == 0) {
                LOGI("extension %s: supported (v%u)", name, ext.extensionVersion);
                return true;
            }
        }
        LOGI("extension %s: NOT supported", name);
        return false;
    };

    // フェーズ1の検証項目としてログに残す 4 種
    const bool hasAndroidCreateInstance = supported(XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME);
    const bool hasOpenGles = supported(XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME);
    hasCylinder = supported(XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME);
    hasLayerSettings = supported(XR_FB_COMPOSITION_LAYER_SETTINGS_EXTENSION_NAME);
    // 遅延の削減と計測に使う。どちらも無くても表示はできる
    hasRefreshRate = supported(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
    hasConvertTimespec = supported(XR_KHR_CONVERT_TIMESPEC_TIME_EXTENSION_NAME);
    // ハンドトラッキング（手をコントローラーのように使う）。無ければ Touch コントローラーのみで動作
    hasHandTracking = supported(XR_EXT_HAND_TRACKING_EXTENSION_NAME);
    hasHandTrackingAim = hasHandTracking && supported(XR_FB_HAND_TRACKING_AIM_EXTENSION_NAME);
    hasHandInteraction = supported(XR_EXT_HAND_INTERACTION_EXTENSION_NAME);

    if (!hasAndroidCreateInstance || !hasOpenGles) {
        LOGE("required extensions are missing");
        return false;
    }
    if (!hasCylinder) {
        LOGW("cylinder layer is unavailable; falling back to quad layer");
    }
    if (!hasRefreshRate) {
        LOGW("display refresh rate cannot be changed; staying at the runtime default");
    }
    if (!hasConvertTimespec) {
        // predictedDisplayTime（XrTime）と受信時刻（CLOCK_MONOTONIC）を同じ時計に揃えられない
        LOGW("XrTime cannot be converted to CLOCK_MONOTONIC; latency_display is omitted from the net stats");
    }

    std::vector<const char*> enabled = {
        XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME,
        XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME,
    };
    if (hasCylinder) {
        enabled.push_back(XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME);
    }
    if (hasLayerSettings) {
        enabled.push_back(XR_FB_COMPOSITION_LAYER_SETTINGS_EXTENSION_NAME);
    }
    if (hasRefreshRate) {
        enabled.push_back(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
    }
    if (hasConvertTimespec) {
        enabled.push_back(XR_KHR_CONVERT_TIMESPEC_TIME_EXTENSION_NAME);
    }
    if (hasHandTracking) {
        enabled.push_back(XR_EXT_HAND_TRACKING_EXTENSION_NAME);
    }
    if (hasHandTrackingAim) {
        enabled.push_back(XR_FB_HAND_TRACKING_AIM_EXTENSION_NAME);
    }
    if (hasHandInteraction) {
        enabled.push_back(XR_EXT_HAND_INTERACTION_EXTENSION_NAME);
    }

    XrInstanceCreateInfoAndroidKHR androidInfo{XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
    androidInfo.applicationVM = app->activity->vm;
    androidInfo.applicationActivity = app->activity->clazz;

    XrInstanceCreateInfo createInfo{XR_TYPE_INSTANCE_CREATE_INFO};
    createInfo.next = &androidInfo;
    strncpy(createInfo.applicationInfo.applicationName, "vellum", XR_MAX_APPLICATION_NAME_SIZE - 1);
    createInfo.applicationInfo.applicationVersion = 1;
    strncpy(createInfo.applicationInfo.engineName, "vellum", XR_MAX_ENGINE_NAME_SIZE - 1);
    createInfo.applicationInfo.engineVersion = 1;
    // 使う機能は 1.0 の範囲で足りるため、ランタイム互換性の高い 1.0 を要求する
    createInfo.applicationInfo.apiVersion = XR_API_VERSION_1_0;
    createInfo.enabledExtensionCount = static_cast<uint32_t>(enabled.size());
    createInfo.enabledExtensionNames = enabled.data();

    if (!XrCheck(XR_NULL_HANDLE, xrCreateInstance(&createInfo, &instance), "xrCreateInstance")) {
        return false;
    }

    XrInstanceProperties props{XR_TYPE_INSTANCE_PROPERTIES};
    if (XrCheck(instance, xrGetInstanceProperties(instance, &props), "xrGetInstanceProperties")) {
        LOGI("runtime: %s %u.%u.%u", props.runtimeName, XR_VERSION_MAJOR(props.runtimeVersion),
             XR_VERSION_MINOR(props.runtimeVersion), XR_VERSION_PATCH(props.runtimeVersion));
    }
    return true;
}

bool XrContext::InitSystem() {
    XrSystemGetInfo getInfo{XR_TYPE_SYSTEM_GET_INFO};
    getInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    if (!XrCheck(instance, xrGetSystem(instance, &getInfo, &systemId), "xrGetSystem")) {
        return false;
    }

    XrSystemProperties props{XR_TYPE_SYSTEM_PROPERTIES};
    XrSystemHandTrackingPropertiesEXT handProps{XR_TYPE_SYSTEM_HAND_TRACKING_PROPERTIES_EXT};
    if (hasHandTracking) {
        props.next = &handProps;
    }
    if (!XrCheck(instance, xrGetSystemProperties(instance, systemId, &props), "xrGetSystemProperties")) {
        return false;
    }
    if (hasHandTracking && handProps.supportsHandTracking != XR_TRUE) {
        LOGW("system does not support hand tracking; disabling XR_EXT_hand_tracking");
        hasHandTracking = false;
        hasHandTrackingAim = false;
    }
    maxSwapchainWidth = props.graphicsProperties.maxSwapchainImageWidth;
    maxSwapchainHeight = props.graphicsProperties.maxSwapchainImageHeight;
    LOGI("system: %s vendor=0x%x maxSwapchainImageWidth=%u maxSwapchainImageHeight=%u maxLayerCount=%u "
         "handTracking=%d handAim=%d handInteraction=%d",
         props.systemName, props.vendorId, maxSwapchainWidth, maxSwapchainHeight,
         props.graphicsProperties.maxLayerCount, hasHandTracking ? 1 : 0, hasHandTrackingAim ? 1 : 0,
         hasHandInteraction ? 1 : 0);
    return true;
}

bool XrContext::InitEgl() {
    // OpenXR の仕様上、session 生成前に必ず呼ぶ必要がある
    // Khronos ローダーの .so は拡張関数をエクスポートしないため、xrGetInstanceProcAddr で取得する
    PFN_xrGetOpenGLESGraphicsRequirementsKHR getRequirements = nullptr;
    if (!XrCheck(instance,
                 xrGetInstanceProcAddr(instance, "xrGetOpenGLESGraphicsRequirementsKHR",
                                       reinterpret_cast<PFN_xrVoidFunction*>(&getRequirements)),
                 "xrGetInstanceProcAddr(xrGetOpenGLESGraphicsRequirementsKHR)") ||
        getRequirements == nullptr) {
        return false;
    }
    XrGraphicsRequirementsOpenGLESKHR requirements{XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_ES_KHR};
    if (!XrCheck(instance, getRequirements(instance, systemId, &requirements),
                 "xrGetOpenGLESGraphicsRequirementsKHR")) {
        return false;
    }

    eglDisplay_ = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (eglDisplay_ == EGL_NO_DISPLAY || !eglInitialize(eglDisplay_, nullptr, nullptr)) {
        LOGE("eglInitialize failed: 0x%x", eglGetError());
        return false;
    }

    // アイバッファは描かないので、コンテキストを current にするための 1x1 pbuffer だけを作る
    const EGLint configAttribs[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR,
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_NONE,
    };
    EGLint numConfigs = 0;
    if (!eglChooseConfig(eglDisplay_, configAttribs, &eglConfig_, 1, &numConfigs) || numConfigs < 1) {
        LOGE("eglChooseConfig failed: 0x%x", eglGetError());
        return false;
    }

    // ES 3 を要求すると実装がサポートする最新の 3.x（Quest では 3.2）が返る
    const EGLint contextAttribs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    eglContext_ = eglCreateContext(eglDisplay_, eglConfig_, EGL_NO_CONTEXT, contextAttribs);
    if (eglContext_ == EGL_NO_CONTEXT) {
        LOGE("eglCreateContext failed: 0x%x", eglGetError());
        return false;
    }

    const EGLint pbufferAttribs[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
    eglSurface_ = eglCreatePbufferSurface(eglDisplay_, eglConfig_, pbufferAttribs);
    if (eglSurface_ == EGL_NO_SURFACE) {
        LOGE("eglCreatePbufferSurface failed: 0x%x", eglGetError());
        return false;
    }
    if (!eglMakeCurrent(eglDisplay_, eglSurface_, eglSurface_, eglContext_)) {
        LOGE("eglMakeCurrent failed: 0x%x", eglGetError());
        return false;
    }

    GLint major = 0;
    GLint minor = 0;
    glGetIntegerv(GL_MAJOR_VERSION, &major);
    glGetIntegerv(GL_MINOR_VERSION, &minor);
    LOGI("GL_VERSION: %s (required %u.%u - %u.%u)", glGetString(GL_VERSION),
         XR_VERSION_MAJOR(requirements.minApiVersionSupported),
         XR_VERSION_MINOR(requirements.minApiVersionSupported),
         XR_VERSION_MAJOR(requirements.maxApiVersionSupported),
         XR_VERSION_MINOR(requirements.maxApiVersionSupported));
    if (XR_MAKE_VERSION(major, minor, 0) < requirements.minApiVersionSupported) {
        LOGE("OpenGL ES %d.%d is older than the runtime requires", major, minor);
        return false;
    }
    return true;
}

bool XrContext::CreateSession() {
    XrGraphicsBindingOpenGLESAndroidKHR binding{XR_TYPE_GRAPHICS_BINDING_OPENGL_ES_ANDROID_KHR};
    binding.display = eglDisplay_;
    binding.config = eglConfig_;
    binding.context = eglContext_;

    XrSessionCreateInfo createInfo{XR_TYPE_SESSION_CREATE_INFO};
    createInfo.next = &binding;
    createInfo.systemId = systemId;
    if (!XrCheck(instance, xrCreateSession(instance, &createInfo, &session), "xrCreateSession")) {
        return false;
    }

    XrReferenceSpaceCreateInfo spaceInfo{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    spaceInfo.poseInReferenceSpace = kIdentityPose;

    spaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    if (!XrCheck(instance, xrCreateReferenceSpace(session, &spaceInfo, &localSpace),
                 "xrCreateReferenceSpace(LOCAL)")) {
        return false;
    }

    spaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    return XrCheck(instance, xrCreateReferenceSpace(session, &spaceInfo, &viewSpace_),
                   "xrCreateReferenceSpace(VIEW)");
}

void XrContext::InitOptionalExtensions() {
    if (hasConvertTimespec &&
        !GetInstanceProc(instance, "xrConvertTimeToTimespecTimeKHR", &convertTimeToTimespec_)) {
        hasConvertTimespec = false;
        LOGW("xrConvertTimeToTimespecTimeKHR is unavailable; latency_display is omitted from the net stats");
    }

    if (!hasRefreshRate) {
        return;
    }
    if (!GetInstanceProc(instance, "xrEnumerateDisplayRefreshRatesFB", &enumerateRefreshRates_) ||
        !GetInstanceProc(instance, "xrGetDisplayRefreshRateFB", &getRefreshRate_) ||
        !GetInstanceProc(instance, "xrRequestDisplayRefreshRateFB", &requestRefreshRate_)) {
        hasRefreshRate = false;
        LOGW("XR_FB_display_refresh_rate functions are unavailable; staying at the runtime default");
        return;
    }
    uint32_t count = 0;
    if (XrCheck(instance, enumerateRefreshRates_(session, 0, &count, nullptr),
                "xrEnumerateDisplayRefreshRatesFB") &&
        count > 0) {
        refreshRates_.assign(count, 0.0f);
        if (XrCheck(instance, enumerateRefreshRates_(session, count, &count, refreshRates_.data()),
                    "xrEnumerateDisplayRefreshRatesFB")) {
            refreshRates_.resize(count);
        } else {
            refreshRates_.clear();
        }
    }
    XrCheck(instance, getRefreshRate_(session, &displayRefreshRate), "xrGetDisplayRefreshRateFB");

    std::string list;
    for (const float rate : refreshRates_) {
        char text[16];
        snprintf(text, sizeof(text), "%s%.1f", list.empty() ? "" : " ", rate);
        list += text;
    }
    LOGI("display refresh rates: [%s]Hz (current %.1fHz)", list.empty() ? "none" : list.c_str(),
         displayRefreshRate);
}

void XrContext::RequestRefreshRate(int requestedHz) {
    if (requestedHz == requestedRefreshHz_) {
        return;
    }
    requestedRefreshHz_ = requestedHz;
    ApplyRefreshRate();
}

void XrContext::ApplyRefreshRate() {
    if (!hasRefreshRate || refreshRates_.empty() || requestedRefreshHz_ < 0) {
        return;
    }
    // 表示の周期がそのまま「届いたタイルが次のフレームに乗るまでの待ち」と「フレームの開始から
    // 表示までの時間」になるので、既定では対応する最大（Quest 3S なら 90 か 120）を使う
    bool matched = false;
    const float target = SelectRefreshRate(refreshRates_, requestedRefreshHz_, &matched);
    if (!matched) {
        LOGW("debug.vellum.refresh=%d is not supported; requesting the maximum %.1fHz", requestedRefreshHz_,
             target);
    }

    float current = 0.0f;
    if (XR_SUCCEEDED(getRefreshRate_(session, &current))) {
        displayRefreshRate = current;
    }
    if (std::fabs(current - target) < 0.01f) {
        LOGI("display refresh rate: %.1fHz (debug.vellum.refresh=%d)", current, requestedRefreshHz_);
        return;
    }
    // 切り替えは非同期。反映されると XR_TYPE_EVENT_DATA_DISPLAY_REFRESH_RATE_CHANGED_FB が届く
    if (XrCheck(instance, requestRefreshRate_(session, target), "xrRequestDisplayRefreshRateFB")) {
        LOGI("display refresh rate requested: %.1fHz (current %.1fHz, debug.vellum.refresh=%d)", target,
             current, requestedRefreshHz_);
    }
}

bool XrContext::ToMonotonicMicros(XrTime time, int64_t* micros) const {
    if (convertTimeToTimespec_ == nullptr) {
        return false;
    }
    // XR_KHR_convert_timespec_time の timespec は CLOCK_MONOTONIC。
    // Android の libc++ の steady_clock も CLOCK_MONOTONIC なので、受信側の時刻とそのまま比べられる
    timespec ts{};
    if (XR_FAILED(convertTimeToTimespec_(instance, time, &ts))) {
        return false;
    }
    *micros = static_cast<int64_t>(ts.tv_sec) * 1000000 + static_cast<int64_t>(ts.tv_nsec) / 1000;
    return true;
}

void XrContext::Shutdown() {
    if (viewSpace_ != XR_NULL_HANDLE) {
        xrDestroySpace(viewSpace_);
        viewSpace_ = XR_NULL_HANDLE;
    }
    if (localSpace != XR_NULL_HANDLE) {
        xrDestroySpace(localSpace);
        localSpace = XR_NULL_HANDLE;
    }
    if (session != XR_NULL_HANDLE) {
        xrDestroySession(session);
        session = XR_NULL_HANDLE;
    }
    if (instance != XR_NULL_HANDLE) {
        xrDestroyInstance(instance);
        instance = XR_NULL_HANDLE;
    }
    if (eglDisplay_ != EGL_NO_DISPLAY) {
        eglMakeCurrent(eglDisplay_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (eglSurface_ != EGL_NO_SURFACE) {
            eglDestroySurface(eglDisplay_, eglSurface_);
        }
        if (eglContext_ != EGL_NO_CONTEXT) {
            eglDestroyContext(eglDisplay_, eglContext_);
        }
        eglTerminate(eglDisplay_);
        eglDisplay_ = EGL_NO_DISPLAY;
        eglSurface_ = EGL_NO_SURFACE;
        eglContext_ = EGL_NO_CONTEXT;
    }
    sessionRunning = false;
}

void XrContext::PollEvents() {
    for (;;) {
        XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
        const XrResult result = xrPollEvent(instance, &event);
        if (result == XR_EVENT_UNAVAILABLE) {
            return;
        }
        if (!XrCheck(instance, result, "xrPollEvent")) {
            return;
        }

        switch (event.type) {
            case XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING:
                LOGW("instance loss pending");
                exitRequested = true;
                return;
            case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED: {
                const auto& changed = *reinterpret_cast<const XrEventDataSessionStateChanged*>(&event);
                HandleSessionStateChanged(changed.state);
                break;
            }
            case XR_TYPE_EVENT_DATA_DISPLAY_REFRESH_RATE_CHANGED_FB: {
                const auto& changed = *reinterpret_cast<const XrEventDataDisplayRefreshRateChangedFB*>(&event);
                LOGI("display refresh rate changed: %.1fHz -> %.1fHz", changed.fromDisplayRefreshRate,
                     changed.toDisplayRefreshRate);
                displayRefreshRate = changed.toDisplayRefreshRate;
                break;
            }
            case XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING: {
                const auto& changed = *reinterpret_cast<const XrEventDataReferenceSpaceChangePending*>(&event);
                if (changed.referenceSpaceType == XR_REFERENCE_SPACE_TYPE_LOCAL) {
                    LOGI("LOCAL space changed by the system");
                    localSpaceChanged_ = true;
                }
                break;
            }
            default:
                break;
        }
    }
}

void XrContext::HandleSessionStateChanged(XrSessionState state) {
    LOGI("session state: %s -> %s", SessionStateName(sessionState), SessionStateName(state));
    sessionState = state;

    switch (state) {
        case XR_SESSION_STATE_READY: {
            XrSessionBeginInfo beginInfo{XR_TYPE_SESSION_BEGIN_INFO};
            beginInfo.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
            if (XrCheck(instance, xrBeginSession(session, &beginInfo), "xrBeginSession")) {
                sessionRunning = true;
                // スリープ復帰などでセッションを開始し直すと既定のレートへ戻ることがあるので、要求し直す
                ApplyRefreshRate();
            }
            break;
        }
        case XR_SESSION_STATE_STOPPING:
            XrCheck(instance, xrEndSession(session), "xrEndSession");
            sessionRunning = false;
            break;
        case XR_SESSION_STATE_EXITING:
        case XR_SESSION_STATE_LOSS_PENDING:
            sessionRunning = false;
            exitRequested = true;
            break;
        default:
            break;
    }
}

bool XrContext::LocateHead(XrTime time, XrPosef* pose) const {
    XrSpaceLocation location{XR_TYPE_SPACE_LOCATION};
    if (XR_FAILED(xrLocateSpace(viewSpace_, localSpace, time, &location))) {
        return false;
    }
    const XrSpaceLocationFlags required =
        XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
    if ((location.locationFlags & required) != required) {
        return false;
    }
    *pose = location.pose;
    return true;
}

bool XrContext::ConsumeLocalSpaceChanged() {
    const bool changed = localSpaceChanged_;
    localSpaceChanged_ = false;
    return changed;
}
