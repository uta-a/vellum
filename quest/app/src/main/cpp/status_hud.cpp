#include "status_hud.h"

#include <algorithm>
#include <cctype>
#include <cstdio>

namespace {

// 表示用フォント（third_party/mini_font5x7.h）は大文字 ASCII の一部しか持たないので大文字化する。
// フォントに無い文字はそのまま描画側で空白扱いになる（status_hud はフォントに依存しない）
std::string ToHudAscii(const std::string& text) {
    std::string out = text;
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return out;
}

std::string TruncateHudText(const std::string& text, size_t maxLength) {
    return text.size() <= maxLength ? text : text.substr(0, maxLength);
}

}  // namespace

HudState DescribeHudState(const HudInput& input) {
    HudState state;
    if (!input.hostConfigured) {
        state.kind = HudKind::kStillImage;
        state.text = "STILL IMAGE";
        state.colorR = 100;
        state.colorG = 100;
        state.colorB = 100;
        return state;
    }
    if (input.receivingVideo || input.receivingTiles) {
        state.kind = HudKind::kReceiving;
        state.text = input.receivingVideo ? "RECEIVING VIDEO" : "RECEIVING TILES";
        state.colorR = 40;
        state.colorG = 190;
        state.colorB = 90;
        return state;
    }
    if (!input.connected && input.searchingLan) {
        state.kind = HudKind::kConnecting;
        char buffer[64];
        std::snprintf(buffer, sizeof(buffer), "SEARCHING LAN / %s:%d",
                      TruncateHudText(ToHudAscii(input.host), 32).c_str(), input.port);
        state.text = buffer;
        state.colorR = 220;
        state.colorG = 190;
        state.colorB = 40;
        return state;
    }
    if (!input.connected && !input.lastError.empty()) {
        state.kind = HudKind::kError;
        char buffer[64];
        std::snprintf(buffer, sizeof(buffer), "ERROR: %s", TruncateHudText(ToHudAscii(input.lastError), 40).c_str());
        state.text = buffer;
        state.colorR = 210;
        state.colorG = 60;
        state.colorB = 50;
        return state;
    }
    state.kind = HudKind::kConnecting;
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "CONNECTING %s:%d", TruncateHudText(ToHudAscii(input.host), 32).c_str(),
                 input.port);
    state.text = buffer;
    state.colorR = 220;
    state.colorG = 190;
    state.colorB = 40;
    return state;
}

HudState HudTracker::Update(const HudInput& input, int64_t nowMicros) {
    HudState state = DescribeHudState(input);
    const bool kindChanged = !hasLastKind_ || state.kind != lastKind_;
    lastKind_ = state.kind;
    hasLastKind_ = true;

    if (state.kind != HudKind::kReceiving) {
        // 受信中以外は隠さない（見落としたくない情報なので、見る邪魔になる心配も薄い）
        state.visible = true;
        return state;
    }
    if (kindChanged) {
        // 受信中になった瞬間。ここから 3 秒間表示してから隠す
        receivingSinceMicros_ = nowMicros;
        state.visible = true;
        return state;
    }
    state.visible = (nowMicros - receivingSinceMicros_) < kHudHideAfterMicros;
    return state;
}
