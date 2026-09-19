// LAN 探索（docs/protocol.md「LAN 探索」）の形式と送り元の判定を、Android なしでホスト上から検証する
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <string>
#include <vector>

#include "discovery_protocol.h"

using namespace qvdp;

namespace {

// PC 側（pc/src/discovery.cpp の BuildDiscoveryResponse）と同じ並びの返事を作る
std::vector<uint8_t> MakeResponse(uint32_t nonce, uint16_t tcpPort, const std::string& name) {
    std::vector<uint8_t> out = {'Q', 'V', 'D', 'D', kDiscoveryVersion, kDiscoveryTypeResponse,
                                static_cast<uint8_t>(tcpPort & 0xff), static_cast<uint8_t>(tcpPort >> 8),
                                static_cast<uint8_t>(nonce & 0xff), static_cast<uint8_t>((nonce >> 8) & 0xff),
                                static_cast<uint8_t>((nonce >> 16) & 0xff), static_cast<uint8_t>(nonce >> 24),
                                static_cast<uint8_t>(name.size()), 0, 0, 0};
    out.insert(out.end(), name.begin(), name.end());
    return out;
}

void TestBuildRequest() {
    const std::vector<uint8_t> request = BuildDiscoveryRequest(0x12345678);
    const std::vector<uint8_t> expected = {'Q', 'V', 'D', 'D', 1, 1, 0, 0, 0x78, 0x56, 0x34, 0x12};
    assert(request == expected);
    assert(request.size() == kDiscoveryRequestSize);
}

void TestParseResponse() {
    DiscoveryResponse parsed;
    std::vector<uint8_t> response = MakeResponse(0xdeadbeef, 9700, "MY-PC");
    assert(ParseDiscoveryResponse(response.data(), response.size(), 0xdeadbeef, &parsed));
    assert(parsed.nonce == 0xdeadbeef && parsed.tcpPort == 9700 && parsed.name == "MY-PC");

    // 名前なし・上限いっぱいの名前
    response = MakeResponse(1, 9631, "");
    assert(ParseDiscoveryResponse(response.data(), response.size(), 1, &parsed));
    assert(parsed.name.empty());
    response = MakeResponse(1, 9631, std::string(kMaxDiscoveryNameBytes, 'A'));
    assert(ParseDiscoveryResponse(response.data(), response.size(), 1, &parsed));
    assert(parsed.name.size() == kMaxDiscoveryNameBytes);

    // 制御文字はログに出さないよう置き換える（UTF-8 の多バイトはそのまま）
    response = MakeResponse(1, 9631, std::string("A\nB\x7f") + "\xE3\x81\x82");
    assert(ParseDiscoveryResponse(response.data(), response.size(), 1, &parsed));
    assert(parsed.name == std::string("A?B?") + "\xE3\x81\x82");
}

void TestParseResponseRejects() {
    const std::vector<uint8_t> good = MakeResponse(42, 9631, "PC");
    DiscoveryResponse parsed;
    parsed.name = "unchanged";
    // nonce 不一致
    assert(!ParseDiscoveryResponse(good.data(), good.size(), 43, &parsed));
    // 長さ違い
    assert(!ParseDiscoveryResponse(good.data(), good.size() - 1, 42, &parsed));
    std::vector<uint8_t> bad = good;
    bad.push_back('X');
    assert(!ParseDiscoveryResponse(bad.data(), bad.size(), 42, &parsed));
    assert(!ParseDiscoveryResponse(good.data(), kDiscoveryResponseHeaderSize - 1, 42, &parsed));
    assert(!ParseDiscoveryResponse(nullptr, 0, 42, &parsed));
    std::vector<uint8_t> tooLong = MakeResponse(42, 9631, std::string(kMaxDiscoveryNameBytes + 1, 'A'));
    assert(!ParseDiscoveryResponse(tooLong.data(), tooLong.size(), 42, &parsed));
    // magic 違い（QVDP 本体の magic も拒否する）
    bad = good;
    bad[3] = 'P';
    assert(!ParseDiscoveryResponse(bad.data(), bad.size(), 42, &parsed));
    // version 違い
    bad = good;
    bad[4] = 2;
    assert(!ParseDiscoveryResponse(bad.data(), bad.size(), 42, &parsed));
    // type 違い（自分の問い合わせが返ってきても返事として読まない）
    const std::vector<uint8_t> request = BuildDiscoveryRequest(42);
    assert(!ParseDiscoveryResponse(request.data(), request.size(), 42, &parsed));
    bad = good;
    bad[5] = kDiscoveryTypeRequest;
    assert(!ParseDiscoveryResponse(bad.data(), bad.size(), 42, &parsed));
    // TCP ポート 0
    bad = MakeResponse(42, 0, "PC");
    assert(!ParseDiscoveryResponse(bad.data(), bad.size(), 42, &parsed));
    assert(parsed.name == "unchanged");
}

void TestPrivateIPv4() {
    assert(IsPrivateIPv4(0x0a000001));   // 10.0.0.1
    assert(IsPrivateIPv4(0xac100001));   // 172.16.0.1
    assert(IsPrivateIPv4(0xac1fffff));   // 172.31.255.255
    assert(IsPrivateIPv4(0xc0a80102));   // 192.168.1.2
    assert(!IsPrivateIPv4(0xac0fffff));  // 172.15.255.255
    assert(!IsPrivateIPv4(0xac200000));  // 172.32.0.0
    assert(!IsPrivateIPv4(0x7f000001));  // 127.0.0.1
    assert(!IsPrivateIPv4(0xa9fe0001));  // 169.254.0.1
    assert(!IsPrivateIPv4(0x08080808));  // 8.8.8.8
    assert(!IsPrivateIPv4(0xffffffff));
}

void TestFormatIPv4() {
    assert(FormatIPv4(0xc0a80102) == "192.168.1.2");
    assert(FormatIPv4(0x0a000001) == "10.0.0.1");
    assert(FormatIPv4(0xffffffff) == "255.255.255.255");
}

}  // namespace

int main() {
    TestBuildRequest();
    TestParseResponse();
    TestParseResponseRejects();
    TestPrivateIPv4();
    TestFormatIPv4();
    std::printf("test_discovery_protocol: ok\n");
    return 0;
}
