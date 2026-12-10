#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// LAN 探索（docs/protocol.md「LAN 探索」）の形式。ソケットにも Android にも依存しない
// （ホストテスト tests/test_discovery_protocol.cpp から単体で呼べるようにする）。
// PC 側（pc/src/discovery.{h,cpp}）と同じ形式を扱う。ソケットは lan_discovery.{h,cpp} 側

namespace qvdp {

// 'QVDD'（リトルエンディアンの u32。バイト列では "QVDD"）
constexpr uint32_t kDiscoveryMagic = 0x44445651;
constexpr uint8_t kDiscoveryVersion = 1;
constexpr uint8_t kDiscoveryTypeRequest = 1;
constexpr uint8_t kDiscoveryTypeResponse = 2;
// 問い合わせの宛先 UDP ポート（TCP の既定ポートと同じ番号）
constexpr uint16_t kDiscoveryPort = 9631;
constexpr size_t kDiscoveryRequestSize = 12;
constexpr size_t kDiscoveryResponseHeaderSize = 16;
constexpr size_t kMaxDiscoveryNameBytes = 32;
constexpr size_t kMaxDiscoveryResponseSize = kDiscoveryResponseHeaderSize + kMaxDiscoveryNameBytes;

constexpr uint8_t kOsKindUnknown = 0;
constexpr uint8_t kOsKindWindows = 1;
constexpr uint8_t kOsKindMacOS = 2;

struct DiscoveryResponse {
    uint32_t nonce = 0;
    uint16_t tcpPort = 0;
    // reserved[0] に載る OS 種別（0: unknown, 1: Windows, 2: macOS）。旧サーバーでは 0
    uint8_t osKind = kOsKindUnknown;
    // サーバー名。ログに出すので、制御文字（0x00〜0x1f・0x7f）は '?' に置き換えてある
    std::string name;
};

// 問い合わせ（12 バイト固定）を作る
std::vector<uint8_t> BuildDiscoveryRequest(uint32_t nonce);

// 返事を読む。長さ・magic・version・type が違う、nonce が expectedNonce と違う、tcpPort が 0、
// name_len が上限を超えるなら false（out は変えない）
bool ParseDiscoveryResponse(const uint8_t* data, size_t size, uint32_t expectedNonce, DiscoveryResponse* out);

// ipv4 はホストバイトオーダー（192.168.1.2 なら 0xC0A80102）。10/8・172.16/12・192.168/16 なら true
bool IsPrivateIPv4(uint32_t ipv4);

// ホストバイトオーダーの IPv4 を "a.b.c.d" にする
std::string FormatIPv4(uint32_t ipv4);

}  // namespace qvdp
