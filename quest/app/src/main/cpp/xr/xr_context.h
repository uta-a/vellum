#pragma once

// openxr_platform.h は XR_USE_* に応じて jni.h / EGL の型を参照するため、先に include しておく
#include <jni.h>
#include <EGL/egl.h>
#include <time.h>

#include <cstdint>
#include <vector>

#define XR_USE_PLATFORM_ANDROID
#define XR_USE_GRAPHICS_API_OPENGL_ES
// XR_KHR_convert_timespec_time（XrTime と CLOCK_MONOTONIC の変換）の型を有効にする
#define XR_USE_TIMESPEC
// 拡張関数（xrInitializeLoaderKHR, xrGetOpenGLESGraphicsRequirementsKHR など）のプロトタイプを有効にする
#define XR_EXTENSION_PROTOTYPES
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

struct android_app;

// XR_FAILED ならログを出して false を返す
bool XrCheck(XrInstance instance, XrResult result, const char* what);

// OpenXR instance / system / session / 基本 space と、それを支える EGL コンテキストを保持する。
// すべてのメソッドは android_main のスレッドから呼ぶこと（EGL コンテキストがこのスレッドで current）。
class XrContext {
public:
    bool Init(android_app* app);
    void Shutdown();

    // xrPollEvent を空になるまで処理し、セッション状態遷移に応じて begin/end する
    void PollEvents();

    // VIEW space（頭部）の LOCAL space 上の pose。位置・向きの両方が有効なときだけ true
    bool LocateHead(XrTime time, XrPosef* pose) const;

    // LOCAL space がシステム側で再センタリングされたら true を 1 回だけ返す
    bool ConsumeLocalSpaceChanged();

    // 表示リフレッシュレートを要求する（XR_FB_display_refresh_rate）。
    // requestedHz が 0 なら対応する最大、それ以外は一致するレート（無ければ最大）。
    // 値を覚えておき、セッション開始時にも要求し直す。拡張が無ければ何もしない
    void RequestRefreshRate(int requestedHz);

    // XrTime を CLOCK_MONOTONIC（= steady_clock）のマイクロ秒に直す。
    // XR_KHR_convert_timespec_time が無ければ false
    bool ToMonotonicMicros(XrTime time, int64_t* micros) const;

    XrInstance instance = XR_NULL_HANDLE;
    XrSystemId systemId = XR_NULL_SYSTEM_ID;
    XrSession session = XR_NULL_HANDLE;
    XrSpace localSpace = XR_NULL_HANDLE;

    bool hasCylinder = false;       // XR_KHR_composition_layer_cylinder
    bool hasLayerSettings = false;  // XR_FB_composition_layer_settings
    bool hasRefreshRate = false;    // XR_FB_display_refresh_rate
    bool hasConvertTimespec = false;  // XR_KHR_convert_timespec_time
    bool hasHandTracking = false;     // XR_EXT_hand_tracking（かつ system が対応）
    bool hasHandTrackingAim = false;  // XR_FB_hand_tracking_aim
    bool hasHandInteraction = false;  // XR_EXT_hand_interaction

    // 現在の表示リフレッシュレート（Hz）。XR_FB_display_refresh_rate が無ければ 0
    float displayRefreshRate = 0.0f;

    uint32_t maxSwapchainWidth = 0;
    uint32_t maxSwapchainHeight = 0;

    XrSessionState sessionState = XR_SESSION_STATE_UNKNOWN;
    bool sessionRunning = false;
    bool exitRequested = false;

private:
    bool InitLoader(android_app* app);
    bool CreateInstance(android_app* app);
    bool InitSystem();
    bool InitEgl();
    bool CreateSession();
    // 省略可能な拡張の関数を取得する。失敗しても Init は失敗させず、その拡張を無いものとして扱う
    void InitOptionalExtensions();
    void HandleSessionStateChanged(XrSessionState state);
    void ApplyRefreshRate();

    XrSpace viewSpace_ = XR_NULL_HANDLE;
    bool localSpaceChanged_ = false;

    PFN_xrConvertTimeToTimespecTimeKHR convertTimeToTimespec_ = nullptr;
    PFN_xrEnumerateDisplayRefreshRatesFB enumerateRefreshRates_ = nullptr;
    PFN_xrGetDisplayRefreshRateFB getRefreshRate_ = nullptr;
    PFN_xrRequestDisplayRefreshRateFB requestRefreshRate_ = nullptr;
    std::vector<float> refreshRates_;  // ランタイムが対応するレート（昇順とは限らない）
    int requestedRefreshHz_ = -1;      // RequestRefreshRate の値。未要求は -1

    EGLDisplay eglDisplay_ = EGL_NO_DISPLAY;
    EGLConfig eglConfig_ = nullptr;
    EGLContext eglContext_ = EGL_NO_CONTEXT;
    EGLSurface eglSurface_ = EGL_NO_SURFACE;
};
