#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

// LAN 探索（docs/protocol.md「LAN 探索」）の形式と判定。OS 依存のヘッダは使わない
// （テストから単体で呼べるようにする）。ソケットは discovery_responder.{h,cpp} 側。
// Quest 側（quest/app/src/main/cpp/discovery_protocol.{h,cpp}）と同じ形式を扱う

namespace qvdp {

// 'QVDD'（リトルエンディアンの u32。バイト列では "QVDD"）
constexpr uint32_t kDiscoveryMagic = 0x44445651;
constexpr uint8_t kDiscoveryVersion = 1;
constexpr uint8_t kDiscoveryTypeRequest = 1;
constexpr uint8_t kDiscoveryTypeResponse = 2;
// 問い合わせを待つ UDP ポート（TCP の既定ポートと同じ番号。TCP のポートを変えても探索はこのポート）
constexpr uint16_t kDiscoveryPort = 9631;
constexpr size_t kDiscoveryRequestSize = 12;
constexpr size_t kDiscoveryResponseHeaderSize = 16;
// サーバー名（PC のコンピューター名）の上限バイト数（UTF-8）
constexpr size_t kMaxDiscoveryNameBytes = 32;
constexpr size_t kMaxDiscoveryResponseSize = kDiscoveryResponseHeaderSize + kMaxDiscoveryNameBytes;
// 同じ送り元へ返事を返す上限（1 秒あたり）
constexpr int kMaxDiscoveryRepliesPerSecond = 4;

struct DiscoveryResponse {
    uint32_t nonce = 0;
    uint16_t tcpPort = 0;
    std::string name;
};

// 問い合わせ（12 バイト固定）を作る
std::vector<uint8_t> BuildDiscoveryRequest(uint32_t nonce);
// 問い合わせを読む。長さ・magic・version・type が違えば false
bool ParseDiscoveryRequest(const uint8_t* data, size_t size, uint32_t* nonce);

// 返事を作る。name は kMaxDiscoveryNameBytes を超えるぶんを UTF-8 の文字境界で切り詰める
std::vector<uint8_t> BuildDiscoveryResponse(uint32_t nonce, uint16_t tcpPort, const std::string& name);
// 返事を読む。長さ・magic・version・type が違う、nonce が expectedNonce と違う、tcpPort が 0、
// name_len が上限を超えるなら false（out は変えない）
bool ParseDiscoveryResponse(const uint8_t* data, size_t size, uint32_t expectedNonce, DiscoveryResponse* out);

// text を maxBytes 以下に切り詰める。UTF-8 の複数バイト文字の途中では切らない
std::string TruncateUtf8(const std::string& text, size_t maxBytes);

// ipv4 はホストバイトオーダー（192.168.1.2 なら 0xC0A80102）。10/8・172.16/12・192.168/16 なら true
bool IsPrivateIPv4(uint32_t ipv4);

// 同じ送り元への返事を 1 秒に kMaxDiscoveryRepliesPerSecond 回までに制限する。
// 覚えておく送り元の数にも上限を置き、あふれて空きが作れないときは断る（返事を増やす側に倒さない）
class DiscoveryRateLimiter {
public:
    static constexpr size_t kMaxTrackedSources = 256;

    // nowMs は単調増加の時刻（ミリ秒）。返事してよければ true（回数に数える）
    bool Allow(uint32_t ipv4, int64_t nowMs);

private:
    struct Window {
        int64_t startMs = 0;
        int count = 0;
    };
    std::unordered_map<uint32_t, Window> windows_;
};

}  // namespace qvdp
