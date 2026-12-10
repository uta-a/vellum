#include "connection_store.h"

#include <cctype>
#include <cstdlib>

namespace {

constexpr int kConnectionVersion = 1;
// DNS 名の上限（253）に余裕を持たせた値。setprop の値は PROP_VALUE_MAX（92）未満なので、保存値としても十分
constexpr size_t kMaxHostLength = 255;

std::string Trim(const std::string& text) {
    size_t begin = 0;
    size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin]))) {
        ++begin;
    }
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) {
        --end;
    }
    return text.substr(begin, end - begin);
}

// 10 進の整数だけを受け付ける（符号・16 進・後ろのゴミは不可）
bool ParseDecimal(const std::string& text, long* value) {
    if (text.empty() || text.size() > 9) {
        return false;
    }
    for (const char c : text) {
        if (c < '0' || c > '9') {
            return false;
        }
    }
    *value = std::strtol(text.c_str(), nullptr, 10);
    return true;
}

bool IsValidPort(long port) { return port >= 1 && port <= 65535; }

}  // namespace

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

HostProperty ClassifyHostProperty(const std::string& value) {
    if (value.empty()) {
        return HostProperty::kUnset;
    }
    if (value == "none") {
        return HostProperty::kStillImage;
    }
    if (value.size() > kMaxHostLength || !IsPlausibleHost(value)) {
        return HostProperty::kInvalid;
    }
    return HostProperty::kExplicit;
}

ResolvedEndpoint ResolveEndpoint(const std::string& hostProperty, int port, const ConnectionEndpoint* saved) {
    ResolvedEndpoint resolved;
    resolved.port = port;
    switch (ClassifyHostProperty(hostProperty)) {
        case HostProperty::kExplicit:
            resolved.host = hostProperty;
            resolved.explicitHost = true;
            break;
        case HostProperty::kUnset:
            if (saved != nullptr) {
                resolved.host = saved->host;
                resolved.port = saved->port;
            } else {
                resolved.host = kDefaultHost;
            }
            break;
        case HostProperty::kStillImage:
        case HostProperty::kInvalid:
            break;
    }
    return resolved;
}

bool ShouldSaveConnection(const ResolvedEndpoint& resolved, const ConnectionEndpoint* saved) {
    if (!resolved.explicitHost || resolved.host.empty()) {
        return false;
    }
    return saved == nullptr || saved->host != resolved.host || saved->port != resolved.port;
}

std::string SerializeConnection(const ConnectionEndpoint& endpoint) {
    return "version=" + std::to_string(kConnectionVersion) + "\n" + "host=" + endpoint.host + "\n" +
           "port=" + std::to_string(endpoint.port) + "\n";
}

bool ParseConnection(const std::string& text, ConnectionEndpoint* out) {
    bool hasVersion = false;
    long version = 0;
    bool hasHost = false;
    std::string host;
    bool hasPort = false;
    long port = 0;

    size_t start = 0;
    while (start <= text.size()) {
        size_t end = text.find('\n', start);
        if (end == std::string::npos) {
            end = text.size();
        }
        const std::string line = text.substr(start, end - start);
        start = end + 1;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        const std::string key = Trim(line.substr(0, eq));
        const std::string value = Trim(line.substr(eq + 1));
        if (key == "version") {
            hasVersion = ParseDecimal(value, &version);
        } else if (key == "host") {
            host = value;
            hasHost = true;
        } else if (key == "port") {
            hasPort = ParseDecimal(value, &port);
        }
    }

    // 知らない版の形式・欠けた項目は丸ごと使わない（既定の接続先に戻る）
    if (!hasVersion || version != kConnectionVersion || !hasHost || !hasPort) {
        return false;
    }
    // 保存値も setprop と同じ基準で検証する（"none" や空は接続先として保存しない）
    if (ClassifyHostProperty(host) != HostProperty::kExplicit || !IsValidPort(port)) {
        return false;
    }
    out->host = host;
    out->port = static_cast<int>(port);
    return true;
}

LanDiscoveryDecision LanEndpointSelector::Update(const LanDiscoveryInput& input) {
    LanDiscoveryDecision decision;
    decision.target = input.base;

    // 明示値・静止画モードでは探索しない。候補も持ち越さない
    if (input.hostExplicit || input.base.host.empty()) {
        hasCandidate_ = false;
        return decision;
    }
    // 候補が保存されて base になった（または返事が base と同じだった）ら、候補は要らない
    if (hasCandidate_ && candidate_ == input.base) {
        hasCandidate_ = false;
    }

    if (input.connected) {
        if (hasCandidate_) {
            decision.target = candidate_;
            // 候補につながったら保存する（次のポーリングで保存値が base になり、候補は外れる）
            decision.save = input.connectedTo == candidate_;
        }
        return decision;
    }

    decision.search = true;
    if (hasRejected_ && input.nowMs >= rejectedUntilMs_) {
        hasRejected_ = false;
    }
    if (hasCandidate_ && input.nowMs - candidateSinceMs_ >= kLanCandidateConnectGraceMs) {
        // つながらなかった候補は諦めて base（保存値 / USB）に戻る
        hasRejected_ = true;
        rejected_ = candidate_;
        rejectedUntilMs_ = input.nowMs + kLanCandidateRetryAfterMs;
        hasCandidate_ = false;
    }
    // 候補を試している間（待ち時間内）は別の返事で差し替えない。LAN に PC が複数あると返事が交互に届き、
    // 差し替えのたびに接続をやり直して、どの候補にもつながれなくなるため
    if (input.hasReply && !hasCandidate_ && !input.reply.host.empty() && input.reply != input.base &&
        !(hasRejected_ && input.reply == rejected_)) {
        // 同じ候補の返事が続いても待ち時間は延ばさない（延ばすと、つながらない相手から離れられない）
        hasCandidate_ = true;
        candidate_ = input.reply;
        candidateSinceMs_ = input.nowMs;
    }
    if (hasCandidate_) {
        decision.target = candidate_;
    }
    return decision;
}
