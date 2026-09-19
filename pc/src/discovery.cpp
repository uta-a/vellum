#include "discovery.h"

namespace qvdp {

namespace {

constexpr int64_t kRateWindowMs = 1000;

void PutU16(std::vector<uint8_t>* out, size_t offset, uint16_t value) {
    (*out)[offset] = static_cast<uint8_t>(value & 0xff);
    (*out)[offset + 1] = static_cast<uint8_t>(value >> 8);
}

void PutU32(std::vector<uint8_t>* out, size_t offset, uint32_t value) {
    for (size_t i = 0; i < 4; ++i) {
        (*out)[offset + i] = static_cast<uint8_t>((value >> (8 * i)) & 0xff);
    }
}

uint16_t GetU16(const uint8_t* data) {
    return static_cast<uint16_t>(data[0] | (data[1] << 8));
}

uint32_t GetU32(const uint8_t* data) {
    return static_cast<uint32_t>(data[0]) | (static_cast<uint32_t>(data[1]) << 8) |
           (static_cast<uint32_t>(data[2]) << 16) | (static_cast<uint32_t>(data[3]) << 24);
}

// magic・version・type の共通部分（先頭 6 バイト）
bool CheckHeader(const uint8_t* data, uint8_t type) {
    return GetU32(data) == kDiscoveryMagic && data[4] == kDiscoveryVersion && data[5] == type;
}

}  // namespace

std::vector<uint8_t> BuildDiscoveryRequest(uint32_t nonce) {
    // u32 magic / u8 version / u8 type / u16 reserved(0) / u32 nonce
    std::vector<uint8_t> out(kDiscoveryRequestSize, 0);
    PutU32(&out, 0, kDiscoveryMagic);
    out[4] = kDiscoveryVersion;
    out[5] = kDiscoveryTypeRequest;
    PutU32(&out, 8, nonce);
    return out;
}

bool ParseDiscoveryRequest(const uint8_t* data, size_t size, uint32_t* nonce) {
    if (data == nullptr || size != kDiscoveryRequestSize || !CheckHeader(data, kDiscoveryTypeRequest)) {
        return false;
    }
    *nonce = GetU32(data + 8);
    return true;
}

std::vector<uint8_t> BuildDiscoveryResponse(uint32_t nonce, uint16_t tcpPort, const std::string& name) {
    // u32 magic / u8 version / u8 type / u16 tcp_port / u32 nonce / u8 name_len / u8[3] reserved(0) /
    // u8[name_len] name
    const std::string trimmed = TruncateUtf8(name, kMaxDiscoveryNameBytes);
    std::vector<uint8_t> out(kDiscoveryResponseHeaderSize + trimmed.size(), 0);
    PutU32(&out, 0, kDiscoveryMagic);
    out[4] = kDiscoveryVersion;
    out[5] = kDiscoveryTypeResponse;
    PutU16(&out, 6, tcpPort);
    PutU32(&out, 8, nonce);
    out[12] = static_cast<uint8_t>(trimmed.size());
    for (size_t i = 0; i < trimmed.size(); ++i) {
        out[kDiscoveryResponseHeaderSize + i] = static_cast<uint8_t>(trimmed[i]);
    }
    return out;
}

bool ParseDiscoveryResponse(const uint8_t* data, size_t size, uint32_t expectedNonce, DiscoveryResponse* out) {
    if (data == nullptr || size < kDiscoveryResponseHeaderSize || size > kMaxDiscoveryResponseSize ||
        !CheckHeader(data, kDiscoveryTypeResponse)) {
        return false;
    }
    const size_t nameLength = data[12];
    if (nameLength > kMaxDiscoveryNameBytes || size != kDiscoveryResponseHeaderSize + nameLength) {
        return false;
    }
    const uint16_t tcpPort = GetU16(data + 6);
    const uint32_t nonce = GetU32(data + 8);
    if (nonce != expectedNonce || tcpPort == 0) {
        return false;
    }
    out->nonce = nonce;
    out->tcpPort = tcpPort;
    out->name.assign(reinterpret_cast<const char*>(data + kDiscoveryResponseHeaderSize), nameLength);
    return true;
}

std::string TruncateUtf8(const std::string& text, size_t maxBytes) {
    if (text.size() <= maxBytes) {
        return text;
    }
    size_t end = maxBytes;
    // 切る位置が継続バイト（10xxxxxx）なら、その文字の先頭まで戻して文字ごと落とす
    while (end > 0 && (static_cast<uint8_t>(text[end]) & 0xc0) == 0x80) {
        --end;
    }
    return text.substr(0, end);
}

bool IsPrivateIPv4(uint32_t ipv4) {
    return (ipv4 & 0xff000000u) == 0x0a000000u ||  // 10.0.0.0/8
           (ipv4 & 0xfff00000u) == 0xac100000u ||  // 172.16.0.0/12
           (ipv4 & 0xffff0000u) == 0xc0a80000u;    // 192.168.0.0/16
}

bool DiscoveryRateLimiter::Allow(uint32_t ipv4, int64_t nowMs) {
    auto it = windows_.find(ipv4);
    if (it == windows_.end()) {
        if (windows_.size() >= kMaxTrackedSources) {
            // 窓が過ぎた送り元を捨てて空きを作る
            for (auto entry = windows_.begin(); entry != windows_.end();) {
                if (nowMs - entry->second.startMs >= kRateWindowMs) {
                    entry = windows_.erase(entry);
                } else {
                    ++entry;
                }
            }
            if (windows_.size() >= kMaxTrackedSources) {
                return false;
            }
        }
        windows_[ipv4] = Window{nowMs, 1};
        return true;
    }
    Window& window = it->second;
    if (nowMs - window.startMs >= kRateWindowMs || nowMs < window.startMs) {
        window.startMs = nowMs;
        window.count = 1;
        return true;
    }
    if (window.count >= kMaxDiscoveryRepliesPerSecond) {
        return false;
    }
    ++window.count;
    return true;
}

}  // namespace qvdp
