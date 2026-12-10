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

bool CreateBooleanAction(XrInstance instance, XrActionSet actionSet, const char* name,
                         const char* localizedName, XrAction* action) {
    XrActionCreateInfo info{XR_TYPE_ACTION_CREATE_INFO};
    strncpy(info.actionName, name, XR_MAX_ACTION_NAME_SIZE - 1);
    strncpy(info.localizedActionName, localizedName, XR_MAX_LOCALIZED_ACTION_NAME_SIZE - 1);
    info.actionType = XR_ACTION_TYPE_BOOLEAN_INPUT;
    return XrCheck(instance, xrCreateAction(actionSet, &info, action), "xrCreateAction");
}

// 左右の手（subaction path）ごとに値を持つアクション
bool CreateHandAction(XrInstance instance, XrActionSet actionSet, const char* name, const char* localizedName,
                      XrActionType type, const XrPath handPaths[2], XrAction* action) {
    XrActionCreateInfo info{XR_TYPE_ACTION_CREATE_INFO};
    strncpy(info.actionName, name, XR_MAX_ACTION_NAME_SIZE - 1);
    strncpy(info.localizedActionName, localizedName, XR_MAX_LOCALIZED_ACTION_NAME_SIZE - 1);
    info.actionType = type;
    info.countSubactionPaths = 2;
    info.subactionPaths = handPaths;
    return XrCheck(instance, xrCreateAction(actionSet, &info, action), "xrCreateAction");
}

bool ToPath(XrInstance instance, const char* text, XrPath* path) {
    return XrCheck(instance, xrStringToPath(instance, text, path), "xrStringToPath");
}

}  // namespace

bool Params::operator==(const Params& other) const {
    return angleDeg == other.angleDeg && radius == other.radius && srgb == other.srgb &&
           flags == other.flags && image == other.image && quad == other.quad &&
           recenter == other.recenter && host == other.host && port == other.port &&
           hostExplicit == other.hostExplicit &&
           refresh == other.refresh && decoder == other.decoder && video == other.video &&
           probe == other.probe;
}

Params ReadParams(const ConnectionEndpoint* savedConnection) {
    Params params;
    ReadFloat("debug.vellum.angle", &params.angleDeg);
    ReadFloat("debug.vellum.radius", &params.radius);
    ReadInt("debug.vellum.srgb", &params.srgb);
    ReadInt("debug.vellum.flags", &params.flags);
    ReadInt("debug.vellum.image", &params.image);
    ReadInt("debug.vellum.quad", &params.quad);
    ReadProperty("debug.vellum.recenter", &params.recenter);
    std::string hostProperty;
    ReadProperty("debug.vellum.host", &hostProperty);
    ReadInt("debug.vellum.port", &params.port);
    ReadInt("debug.vellum.refresh", &params.refresh);
    ReadProperty("debug.vellum.decoder", &params.decoder);
    ReadInt("debug.vellum.video", &params.video);
    ReadProperty("debug.vellum.probe", &params.probe);

    // シリンダーの centralAngle は (0, 2π]、radius は正である必要がある
    params.angleDeg = std::clamp(params.angleDeg, 1.0f, 360.0f);
    params.radius = std::clamp(params.radius, 0.1f, 100.0f);
    if (ClassifyHostProperty(hostProperty) == HostProperty::kInvalid) {
        // 500ms ごとに読み直すので、同じ値で警告を出し続けないよう前回の値を覚えておく
        static std::string rejectedHost;
        if (rejectedHost != hostProperty) {
            rejectedHost = hostProperty;
            LOGW("debug.vellum.host contains unexpected characters; ignoring it");
        }
    }
    params.port = std::clamp(params.port, 1, 65535);
    // 明示値 > 保存値 > 既定（未設定なら USB の adb reverse の PC）。静止画モードは "none" で明示したときだけ
    const ResolvedEndpoint endpoint = ResolveEndpoint(hostProperty, params.port, savedConnection);
    params.host = endpoint.host;
    params.port = endpoint.port;
    params.hostExplicit = endpoint.explicitHost;
    // 負の値は既定（最大）として扱う。対応しない値は XrContext 側で最大に置き換える
    params.refresh = std::max(params.refresh, 0);
    return params;
}

bool ControllerInput::Init(XrInstance instance, XrSession session) {
    instance_ = instance;
    session_ = session;

    if (!ToPath(instance_, "/user/hand/left", &handPaths_[0]) ||
        !ToPath(instance_, "/user/hand/right", &handPaths_[1])) {
        return false;
    }

    XrActionSetCreateInfo setInfo{XR_TYPE_ACTION_SET_CREATE_INFO};
    strncpy(setInfo.actionSetName, "viewer", XR_MAX_ACTION_SET_NAME_SIZE - 1);
    strncpy(setInfo.localizedActionSetName, "Viewer", XR_MAX_LOCALIZED_ACTION_SET_NAME_SIZE - 1);
    if (!XrCheck(instance_, xrCreateActionSet(instance_, &setInfo, &actionSet_), "xrCreateActionSet") ||
        !CreateBooleanAction(instance_, actionSet_, "next_image", "Next image", &nextImage_) ||
        !CreateBooleanAction(instance_, actionSet_, "prev_image", "Previous image", &prevImage_) ||
        !CreateBooleanAction(instance_, actionSet_, "recenter", "Recenter", &recenter_) ||
        !CreateHandAction(instance_, actionSet_, "aim", "Aim", XR_ACTION_TYPE_POSE_INPUT, handPaths_, &aimPose_) ||
        !CreateHandAction(instance_, actionSet_, "trigger", "Trigger", XR_ACTION_TYPE_FLOAT_INPUT, handPaths_,
                          &trigger_) ||
        !CreateHandAction(instance_, actionSet_, "squeeze", "Squeeze", XR_ACTION_TYPE_FLOAT_INPUT, handPaths_,
                          &squeeze_) ||
        !CreateHandAction(instance_, actionSet_, "thumbstick_y", "Thumbstick Y", XR_ACTION_TYPE_FLOAT_INPUT,
                          handPaths_, &thumbstickY_)) {
        return false;
    }

    XrPath profile = XR_NULL_PATH;
    XrPath aClick = XR_NULL_PATH;
    XrPath bClick = XR_NULL_PATH;
    XrPath xClick = XR_NULL_PATH;
    XrPath aimPaths[2] = {XR_NULL_PATH, XR_NULL_PATH};
    XrPath triggerPaths[2] = {XR_NULL_PATH, XR_NULL_PATH};
    XrPath squeezePaths[2] = {XR_NULL_PATH, XR_NULL_PATH};
    XrPath stickPaths[2] = {XR_NULL_PATH, XR_NULL_PATH};
    if (!XrCheck(instance_, xrStringToPath(instance_, "/interaction_profiles/oculus/touch_controller", &profile),
                 "xrStringToPath") ||
        !XrCheck(instance_, xrStringToPath(instance_, "/user/hand/right/input/a/click", &aClick),
                 "xrStringToPath") ||
        !XrCheck(instance_, xrStringToPath(instance_, "/user/hand/right/input/b/click", &bClick),
                 "xrStringToPath") ||
        !XrCheck(instance_, xrStringToPath(instance_, "/user/hand/left/input/x/click", &xClick),
                 "xrStringToPath") ||
        !ToPath(instance_, "/user/hand/left/input/aim/pose", &aimPaths[0]) ||
        !ToPath(instance_, "/user/hand/right/input/aim/pose", &aimPaths[1]) ||
        !ToPath(instance_, "/user/hand/left/input/trigger/value", &triggerPaths[0]) ||
        !ToPath(instance_, "/user/hand/right/input/trigger/value", &triggerPaths[1]) ||
        !ToPath(instance_, "/user/hand/left/input/squeeze/value", &squeezePaths[0]) ||
        !ToPath(instance_, "/user/hand/right/input/squeeze/value", &squeezePaths[1]) ||
        !ToPath(instance_, "/user/hand/left/input/thumbstick/y", &stickPaths[0]) ||
        !ToPath(instance_, "/user/hand/right/input/thumbstick/y", &stickPaths[1])) {
        return false;
    }

    const XrActionSuggestedBinding bindings[] = {
        {nextImage_, aClick},
        {prevImage_, bClick},
        {recenter_, xClick},
        {aimPose_, aimPaths[0]},
        {aimPose_, aimPaths[1]},
        {trigger_, triggerPaths[0]},
        {trigger_, triggerPaths[1]},
        {squeeze_, squeezePaths[0]},
        {squeeze_, squeezePaths[1]},
        {thumbstickY_, stickPaths[0]},
        {thumbstickY_, stickPaths[1]},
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
    if (!XrCheck(instance_, xrAttachSessionActionSets(session_, &attachInfo), "xrAttachSessionActionSets")) {
        return false;
    }

    // aim pose の action space。作れなくてもボタン操作は使えるので、その手のレイ操作だけ無効にする
    for (int i = 0; i < 2; ++i) {
        XrActionSpaceCreateInfo spaceInfo{XR_TYPE_ACTION_SPACE_CREATE_INFO};
        spaceInfo.action = aimPose_;
        spaceInfo.subactionPath = handPaths_[i];
        spaceInfo.poseInActionSpace.orientation.w = 1.0f;
        if (!XrCheck(instance_, xrCreateActionSpace(session_, &spaceInfo, &aimSpaces_[i]), "xrCreateActionSpace")) {
            aimSpaces_[i] = XR_NULL_HANDLE;
        }
    }
    return true;
}

void ControllerInput::Shutdown() {
    for (XrSpace& space : aimSpaces_) {
        if (space != XR_NULL_HANDLE) {
            xrDestroySpace(space);
            space = XR_NULL_HANDLE;
        }
    }
    // action は action set と一緒に破棄される
    if (actionSet_ != XR_NULL_HANDLE) {
        xrDestroyActionSet(actionSet_);
        actionSet_ = XR_NULL_HANDLE;
        nextImage_ = XR_NULL_HANDLE;
        prevImage_ = XR_NULL_HANDLE;
        recenter_ = XR_NULL_HANDLE;
        aimPose_ = XR_NULL_HANDLE;
        trigger_ = XR_NULL_HANDLE;
        squeeze_ = XR_NULL_HANDLE;
        thumbstickY_ = XR_NULL_HANDLE;
    }
    synced_ = false;
}

int ControllerInput::PollImageStep(XrSessionState sessionState, bool* recenterPressed) {
    if (recenterPressed != nullptr) {
        *recenterPressed = false;
    }
    synced_ = false;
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
    synced_ = true;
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

float ControllerInput::ReadFloat(XrAction action, XrPath subactionPath) const {
    XrActionStateGetInfo getInfo{XR_TYPE_ACTION_STATE_GET_INFO};
    getInfo.action = action;
    getInfo.subactionPath = subactionPath;
    XrActionStateFloat state{XR_TYPE_ACTION_STATE_FLOAT};
    if (XR_FAILED(xrGetActionStateFloat(session_, &getInfo, &state)) || !state.isActive) {
        return 0.0f;
    }
    return state.currentState;
}

void ControllerInput::ReadHands(XrSpace space, XrTime time, HandInput hands[2]) const {
    for (int i = 0; i < 2; ++i) {
        hands[i] = HandInput{};
        if (!synced_ || aimSpaces_[i] == XR_NULL_HANDLE) {
            continue;
        }
        XrSpaceLocation location{XR_TYPE_SPACE_LOCATION};
        if (XR_FAILED(xrLocateSpace(aimSpaces_[i], space, time, &location))) {
            continue;
        }
        const XrSpaceLocationFlags required =
            XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
        if ((location.locationFlags & required) != required) {
            continue;
        }
        const XrPosef& pose = location.pose;
        hands[i].active = true;
        hands[i].aim.orientation = {pose.orientation.x, pose.orientation.y, pose.orientation.z, pose.orientation.w};
        hands[i].aim.position = {pose.position.x, pose.position.y, pose.position.z};
        hands[i].trigger = ReadFloat(trigger_, handPaths_[i]);
        hands[i].squeeze = ReadFloat(squeeze_, handPaths_[i]);
        hands[i].stickY = ReadFloat(thumbstickY_, handPaths_[i]);
    }
}
