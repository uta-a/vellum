#pragma once

// openxr_platform.h は XR_USE_* に応じて jni.h / EGL の型を参照するため、先に include しておく
#include <jni.h>
#include <EGL/egl.h>

#define XR_USE_PLATFORM_ANDROID
#define XR_USE_GRAPHICS_API_OPENGL_ES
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

    XrInstance instance = XR_NULL_HANDLE;
    XrSystemId systemId = XR_NULL_SYSTEM_ID;
    XrSession session = XR_NULL_HANDLE;
    XrSpace localSpace = XR_NULL_HANDLE;

    bool hasCylinder = false;       // XR_KHR_composition_layer_cylinder
    bool hasLayerSettings = false;  // XR_FB_composition_layer_settings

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
    void HandleSessionStateChanged(XrSessionState state);

    XrSpace viewSpace_ = XR_NULL_HANDLE;
    bool localSpaceChanged_ = false;

    EGLDisplay eglDisplay_ = EGL_NO_DISPLAY;
    EGLConfig eglConfig_ = nullptr;
    EGLContext eglContext_ = EGL_NO_CONTEXT;
    EGLSurface eglSurface_ = EGL_NO_SURFACE;
};
