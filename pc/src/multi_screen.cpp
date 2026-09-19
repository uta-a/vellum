#include "multi_screen.h"

#include <algorithm>
#include <cstdio>
#include <utility>

#include "tiles.h"

namespace qvdp {

bool ValidateCaptureList(const std::vector<int>& indices, std::string* error) {
    if (indices.empty()) {
        *error = "no monitor index";
        return false;
    }
    if (indices.size() > kMaxScreens) {
        *error = "too many monitors (at most " + std::to_string(kMaxScreens) + ")";
        return false;
    }
    for (size_t i = 0; i < indices.size(); ++i) {
        if (indices[i] < 0 || indices[i] > kMaxCaptureMonitorIndex) {
            *error = "monitor index out of range: " + std::to_string(indices[i]);
            return false;
        }
        for (size_t j = 0; j < i; ++j) {
            if (indices[j] == indices[i]) {
                *error = "monitor index listed twice: " + std::to_string(indices[i]);
                return false;
            }
        }
    }
    return true;
}

bool ParseCaptureList(const std::string& text, std::vector<int>* indices, std::string* error) {
    std::vector<int> parsed;
    size_t begin = 0;
    for (;;) {
        const size_t comma = text.find(',', begin);
        const size_t end = comma == std::string::npos ? text.size() : comma;
        if (end == begin) {
            *error = "empty monitor index in \"" + text + "\"";
            return false;
        }
        // 数字だけを受け付ける（符号・空白・16 進は不可）。桁あふれしないよう上限を超えたら止める
        int value = 0;
        for (size_t i = begin; i < end; ++i) {
            const char c = text[i];
            if (c < '0' || c > '9') {
                *error = "invalid monitor index: " + text.substr(begin, end - begin);
                return false;
            }
            value = value * 10 + (c - '0');
            if (value > kMaxCaptureMonitorIndex) {
                *error = "monitor index out of range: " + text.substr(begin, end - begin);
                return false;
            }
        }
        parsed.push_back(value);
        if (parsed.size() > kMaxScreens) {
            *error = "too many monitors (at most " + std::to_string(kMaxScreens) + ")";
            return false;
        }
        if (comma == std::string::npos) {
            break;
        }
        begin = comma + 1;
    }
    if (!ValidateCaptureList(parsed, error)) {
        return false;
    }
    *indices = std::move(parsed);
    return true;
}

ScreenNegotiation NegotiateScreens(uint32_t clientCapsFlags, size_t serverScreens) {
    ScreenNegotiation result;
    if ((clientCapsFlags & kClientCapMultiScreen) == 0 || serverScreens == 0) {
        return result;
    }
    const size_t declared = ClientCapMaxScreens(clientCapsFlags);
    if (declared == 0) {
        // screen 0 すら受けられないという申告は矛盾している。screen_list の count は申告以下で
        // なければならないので送れない。従来どおり screen 0 だけにする
        return result;
    }
    result.sendScreenList = true;
    result.screenCount = std::min(std::min(declared, kMaxScreens), serverScreens);
    return result;
}

std::vector<ScreenListEntry> MakeScreenListEntries(const std::vector<std::string>& keys,
                                                   size_t count) {
    std::vector<ScreenListEntry> entries;
    const size_t n = std::min(count, kMaxScreens);
    entries.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        ScreenListEntry entry;
        entry.screenId = static_cast<uint32_t>(i);
        if (i < keys.size()) {
            const std::string& key = keys[i];
            const size_t len = std::min(key.size(), kMaxScreenKeyLen);
            entry.key.assign(key.begin(), key.begin() + static_cast<std::ptrdiff_t>(len));
        }
        entries.push_back(std::move(entry));
    }
    return entries;
}

std::string MakeMonitorKey(const std::string& devicePath) {
    std::string key = devicePath;
    // "\\?\DISPLAY#GSM5B09#5&1a2b3c4d&0&UID4353#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}" の
    // 末尾の "#{...}" はモニタのデバイスインターフェースのクラス GUID で、どのモニタでも同じ
    const size_t suffix = key.rfind("#{");
    if (suffix != std::string::npos && !key.empty() && key.back() == '}') {
        key.erase(suffix);
    }
    if (key.size() <= kMaxScreenKeyLen) {
        return key;
    }
    // 収まらなければ、先頭と「元の文字列全体」のハッシュをつなぐ（同じ入力なら同じ key になる）
    const uint32_t hash =
        Fnv1a32(reinterpret_cast<const uint8_t*>(devicePath.data()), devicePath.size());
    char hashText[16];
    std::snprintf(hashText, sizeof(hashText), "#%08x", static_cast<unsigned>(hash));
    const std::string tail = hashText;
    return key.substr(0, kMaxScreenKeyLen - tail.size()) + tail;
}

void SetPacketScreenId(std::vector<uint8_t>* packet, uint32_t screenId) {
    // ヘッダの末尾 4 バイト（オフセット 12）が screen_id（docs/protocol.md「パケット」）
    if (packet->size() < kHeaderSize) {
        return;
    }
    uint8_t* const p = packet->data() + 12;
    p[0] = static_cast<uint8_t>(screenId & 0xff);
    p[1] = static_cast<uint8_t>((screenId >> 8) & 0xff);
    p[2] = static_cast<uint8_t>((screenId >> 16) & 0xff);
    p[3] = static_cast<uint8_t>((screenId >> 24) & 0xff);
}

void ScreenIdSet::Reset() {
    active_.clear();
    removed_.clear();
    active_.insert(0u);
}

bool ScreenIdSet::Add(uint32_t screenId) {
    if (active_.count(screenId) != 0 || removed_.count(screenId) != 0) {
        return false;
    }
    active_.insert(screenId);
    return true;
}

void ScreenIdSet::Remove(uint32_t screenId) {
    if (screenId == 0 || active_.erase(screenId) == 0) {
        return;
    }
    removed_.insert(screenId);
}

ScreenRoute ScreenIdSet::Route(uint32_t screenId) const {
    if (active_.count(screenId) != 0) {
        return ScreenRoute::kDeliver;
    }
    if (removed_.count(screenId) != 0) {
        return ScreenRoute::kDrop;
    }
    return ScreenRoute::kReject;
}

}  // namespace qvdp
