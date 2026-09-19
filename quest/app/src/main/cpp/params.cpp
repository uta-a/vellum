#include "params.h"

#include <sys/system_properties.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iterator>

#include "log.h"

namespace {

// 値が設定されていれば true を返して value に格納する
bool ReadProperty(const char* name, std::string* value) {
    char buffer[PROP_VALUE_MAX] = {};
    if (__system_property_get(name, buffer) <= 0) {
        return false;
    }
    *value = buffer;
    return true;
}

void ReadFloat(const char* name, float* value) {
    std::string text;
    if (!ReadProperty(name, &text)) {
        return;
    }
    char* end = nullptr;
    const float parsed = strtof(text.c_str(), &end);
    // NaN / Inf はシリンダーの形状として無意味なので既定値のままにする
    if (end != text.c_str() && *end == '\0' && std::isfinite(parsed)) {
        *value = parsed;
    }
}

void ReadInt(const char* name, int* value) {
    std::string text;
    if (!ReadProperty(name, &text)) {
        return;
    }
    char* end = nullptr;
    // 0x 付きの 16 進も受け付ける（flags 用）
    const long parsed = strtol(text.c_str(), &end, 0);
    if (end != text.c_str() && *end == '\0') {
        *value = static_cast<int>(parsed);
    }
}

// setprop の値をそのまま getaddrinfo に渡さないよう、ホスト名 / IPv4 / IPv6 リテラルに現れる文字だけ通す
bool IsPlausibleHost(const std::string& host) {
    for (const char c : host) {
        const bool allowed = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                             c == '.' || c == ':' || c == '-' || c == '_';
        if (!allowed) {
            return false;
        }
    }
    return true;
}

bool CreateBooleanAction(XrInstance instance, XrActionSet actionSet, const char* name,
                         const char* localizedName, XrAction* action) {
    XrActionCreateInfo info{XR_TYPE_ACTION_CREATE_INFO};
    strncpy(info.actionName, name, XR_MAX_ACTION_NAME_SIZE - 1);
    strncpy(info.localizedActionName, localizedName, XR_MAX_LOCALIZED_ACTION_NAME_SIZE - 1);
    info.actionType = XR_ACTION_TYPE_BOOLEAN_INPUT;
    return XrCheck(instance, xrCreateAction(actionSet, &info, action), "xrCreateAction");
}

}  // namespace

bool Params::operator==(const Params& other) const {
    return angleDeg == other.angleDeg && radius == other.radius && srgb == other.srgb &&
           flags == other.flags && image == other.image && quad == other.quad &&
           recenter == other.recenter && host == other.host && port == other.port &&
           refresh == other.refresh && decoder == other.decoder && video == other.video &&
           probe == other.probe;
}

Params ReadParams() {
    Params params;
    ReadFloat("debug.vellum.angle", &params.angleDeg);
    ReadFloat("debug.vellum.radius", &params.radius);
    ReadInt("debug.vellum.srgb", &params.srgb);
    ReadInt("debug.vellum.flags", &params.flags);
    ReadInt("debug.vellum.image", &params.image);
    ReadInt("debug.vellum.quad", &params.quad);
    ReadProperty("debug.vellum.recenter", &params.recenter);
    ReadProperty("debug.vellum.host", &params.host);
    // 未設定（空）なら USB（adb reverse）の PC につなぎに行く。静止画モードは "none" で明示したときだけ
    if (params.host.empty()) {
        params.host = kDefaultHost;
    } else if (params.host == "none") {
        params.host.clear();
    }
    ReadInt("debug.vellum.port", &params.port);
    ReadInt("debug.vellum.refresh", &params.refresh);
    ReadProperty("debug.vellum.decoder", &params.decoder);
    ReadInt("debug.vellum.video", &params.video);
    ReadProperty("debug.vellum.probe", &params.probe);

    // シリンダーの centralAngle は (0, 2π]、radius は正である必要がある
    params.angleDeg = std::clamp(params.angleDeg, 1.0f, 360.0f);
    params.radius = std::clamp(params.radius, 0.1f, 100.0f);
    if (!params.host.empty() && !IsPlausibleHost(params.host)) {
        // 500ms ごとに読み直すので、同じ値で警告を出し続けないよう前回の値を覚えておく
        static std::string rejectedHost;
        if (rejectedHost != params.host) {
            rejectedHost = params.host;
            LOGW("debug.vellum.host contains unexpected characters; ignoring it");
        }
        params.host.clear();
    }
    params.port = std::clamp(params.port, 1, 65535);
    // 負の値は既定（最大）として扱う。対応しない値は XrContext 側で最大に置き換える
    params.refresh = std::max(params.refresh, 0);
    return params;
}

bool ControllerInput::Init(XrInstance instance, XrSession session) {
    instance_ = instance;
    session_ = session;

    XrActionSetCreateInfo setInfo{XR_TYPE_ACTION_SET_CREATE_INFO};
    strncpy(setInfo.actionSetName, "viewer", XR_MAX_ACTION_SET_NAME_SIZE - 1);
    strncpy(setInfo.localizedActionSetName, "Viewer", XR_MAX_LOCALIZED_ACTION_SET_NAME_SIZE - 1);
    if (!XrCheck(instance_, xrCreateActionSet(instance_, &setInfo, &actionSet_), "xrCreateActionSet") ||
        !CreateBooleanAction(instance_, actionSet_, "next_image", "Next image", &nextImage_) ||
        !CreateBooleanAction(instance_, actionSet_, "prev_image", "Previous image", &prevImage_) ||
        !CreateBooleanAction(instance_, actionSet_, "recenter", "Recenter", &recenter_)) {
        return false;
    }

    XrPath profile = XR_NULL_PATH;
    XrPath aClick = XR_NULL_PATH;
    XrPath bClick = XR_NULL_PATH;
    XrPath xClick = XR_NULL_PATH;
    if (!XrCheck(instance_, xrStringToPath(instance_, "/interaction_profiles/oculus/touch_controller", &profile),
                 "xrStringToPath") ||
        !XrCheck(instance_, xrStringToPath(instance_, "/user/hand/right/input/a/click", &aClick),
                 "xrStringToPath") ||
        !XrCheck(instance_, xrStringToPath(instance_, "/user/hand/right/input/b/click", &bClick),
                 "xrStringToPath") ||
        !XrCheck(instance_, xrStringToPath(instance_, "/user/hand/left/input/x/click", &xClick),
                 "xrStringToPath")) {
        return false;
    }

    const XrActionSuggestedBinding bindings[] = {
        {nextImage_, aClick},
        {prevImage_, bClick},
        {recenter_, xClick},
    };
    XrInteractionProfileSuggestedBinding suggested{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    suggested.interactionProfile = profile;
    suggested.countSuggestedBindings = static_cast<uint32_t>(std::size(bindings));
    suggested.suggestedBindings = bindings;
    if (!XrCheck(instance_, xrSuggestInteractionProfileBindings(instance_, &suggested),
                 "xrSuggestInteractionProfileBindings")) {
        return false;
    }

    XrSessionActionSetsAttachInfo attachInfo{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    attachInfo.countActionSets = 1;
    attachInfo.actionSets = &actionSet_;
    return XrCheck(instance_, xrAttachSessionActionSets(session_, &attachInfo), "xrAttachSessionActionSets");
}

void ControllerInput::Shutdown() {
    // action は action set と一緒に破棄される
    if (actionSet_ != XR_NULL_HANDLE) {
        xrDestroyActionSet(actionSet_);
        actionSet_ = XR_NULL_HANDLE;
        nextImage_ = XR_NULL_HANDLE;
        prevImage_ = XR_NULL_HANDLE;
        recenter_ = XR_NULL_HANDLE;
    }
}

int ControllerInput::PollImageStep(XrSessionState sessionState, bool* recenterPressed) {
    if (recenterPressed != nullptr) {
        *recenterPressed = false;
    }
    if (actionSet_ == XR_NULL_HANDLE || sessionState != XR_SESSION_STATE_FOCUSED) {
        return 0;
    }

    const XrActiveActionSet active{actionSet_, XR_NULL_PATH};
    XrActionsSyncInfo syncInfo{XR_TYPE_ACTIONS_SYNC_INFO};
    syncInfo.countActiveActionSets = 1;
    syncInfo.activeActionSets = &active;
    if (!XrCheck(instance_, xrSyncActions(session_, &syncInfo), "xrSyncActions")) {
        return 0;
    }
    if (recenterPressed != nullptr) {
        *recenterPressed = WasPressed(recenter_);
    }
    return (WasPressed(nextImage_) ? 1 : 0) - (WasPressed(prevImage_) ? 1 : 0);
}

bool ControllerInput::WasPressed(XrAction action) const {
    XrActionStateGetInfo getInfo{XR_TYPE_ACTION_STATE_GET_INFO};
    getInfo.action = action;
    XrActionStateBoolean state{XR_TYPE_ACTION_STATE_BOOLEAN};
    if (XR_FAILED(xrGetActionStateBoolean(session_, &getInfo, &state))) {
        return false;
    }
    // 押し続けで連続送りしないよう、押した瞬間だけを拾う
    return state.isActive && state.currentState && state.changedSinceLastSync;
}
