// LAN 探索（docs/protocol.md「LAN 探索」）の形式・送り元の判定・返事の回数制限を確認する
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <string>
#include <vector>

#include "discovery.h"

using namespace qvdp;

namespace {

void TestRequestRoundTrip() {
    const std::vector<uint8_t> request = BuildDiscoveryRequest(0x12345678);
    assert(request.size() == kDiscoveryRequestSize);
    // magic はバイト列で "QVDD"、nonce はリトルエンディアン
    assert(request[0] == 'Q' && request[1] == 'V' && request[2] == 'D' && request[3] == 'D');
    assert(request[4] == kDiscoveryVersion && request[5] == kDiscoveryTypeRequest);
    assert(request[8] == 0x78 && request[11] == 0x12);
    uint32_t nonce = 0;
    assert(ParseDiscoveryRequest(request.data(), request.size(), &nonce));
    assert(nonce == 0x12345678);
}

void TestRequestRejects() {
    const std::vector<uint8_t> good = BuildDiscoveryRequest(1);
    uint32_t nonce = 0;
    // 長さ違い（短い・長い）
    assert(!ParseDiscoveryRequest(good.data(), good.size() - 1, &nonce));
    std::vector<uint8_t> longer = good;
    longer.push_back(0);
    assert(!ParseDiscoveryRequest(longer.data(), longer.size(), &nonce));
    assert(!ParseDiscoveryRequest(nullptr, 0, &nonce));
    // magic 違い（QVDP 本体の magic も拒否する）
    std::vector<uint8_t> bad = good;
    bad[3] = 'P';
    assert(!ParseDiscoveryRequest(bad.data(), bad.size(), &nonce));
    // version 違い
    bad = good;
    bad[4] = 2;
    assert(!ParseDiscoveryRequest(bad.data(), bad.size(), &nonce));
    // type 違い（返事を問い合わせとして読まない）
    bad = good;
    bad[5] = kDiscoveryTypeResponse;
    assert(!ParseDiscoveryRequest(bad.data(), bad.size(), &nonce));
}

void TestResponseRoundTrip() {
    const std::vector<uint8_t> response = BuildDiscoveryResponse(0xdeadbeef, 9700, "MY-PC");
    assert(response.size() == kDiscoveryResponseHeaderSize + 5);
    assert(response[5] == kDiscoveryTypeResponse);
    DiscoveryResponse parsed;
    assert(ParseDiscoveryResponse(response.data(), response.size(), 0xdeadbeef, &parsed));
    assert(parsed.nonce == 0xdeadbeef && parsed.tcpPort == 9700 && parsed.name == "MY-PC");

    // 名前なしも可
    const std::vector<uint8_t> empty = BuildDiscoveryResponse(7, 9631, "");
    assert(empty.size() == kDiscoveryResponseHeaderSize);
    assert(ParseDiscoveryResponse(empty.data(), empty.size(), 7, &parsed));
    assert(parsed.name.empty() && parsed.tcpPort == 9631);

    // 長い名前は 32 バイトに切り詰める
    const std::vector<uint8_t> longName = BuildDiscoveryResponse(7, 9631, std::string(40, 'A'));
    assert(longName.size() == kMaxDiscoveryResponseSize);
    assert(ParseDiscoveryResponse(longName.data(), longName.size(), 7, &parsed));
    assert(parsed.name == std::string(32, 'A'));
}

void TestResponseRejects() {
    const std::vector<uint8_t> good = BuildDiscoveryResponse(42, 9631, "PC");
    DiscoveryResponse parsed;
    parsed.name = "unchanged";
    // nonce 不一致
    assert(!ParseDiscoveryResponse(good.data(), good.size(), 43, &parsed));
    assert(parsed.name == "unchanged");
    // 長さ違い（name_len と合わない・ヘッダより短い・上限より長い）
    assert(!ParseDiscoveryResponse(good.data(), good.size() - 1, 42, &parsed));
    std::vector<uint8_t> longer = good;
    longer.push_back('X');
    assert(!ParseDiscoveryResponse(longer.data(), longer.size(), 42, &parsed));
    assert(!ParseDiscoveryResponse(good.data(), kDiscoveryResponseHeaderSize - 1, 42, &parsed));
    std::vector<uint8_t> tooLong(kMaxDiscoveryResponseSize + 1, 0);
    assert(!ParseDiscoveryResponse(tooLong.data(), tooLong.size(), 42, &parsed));
    // name_len が上限を超える
    std::vector<uint8_t> bad = BuildDiscoveryResponse(42, 9631, std::string(32, 'A'));
    bad[12] = 33;
    bad.push_back('A');
    assert(!ParseDiscoveryResponse(bad.data(), bad.size(), 42, &parsed));
    // magic 違い
    bad = good;
    bad[0] = 'X';
    assert(!ParseDiscoveryResponse(bad.data(), bad.size(), 42, &parsed));
    // version 違い
    bad = good;
    bad[4] = 0;
    assert(!ParseDiscoveryResponse(bad.data(), bad.size(), 42, &parsed));
    // type 違い（問い合わせを返事として読まない）
    bad = good;
    bad[5] = kDiscoveryTypeRequest;
    assert(!ParseDiscoveryResponse(bad.data(), bad.size(), 42, &parsed));
    // TCP ポート 0
    bad = good;
    bad[6] = 0;
    bad[7] = 0;
    assert(!ParseDiscoveryResponse(bad.data(), bad.size(), 42, &parsed));
    assert(parsed.name == "unchanged");
}

void TestTruncateUtf8() {
    assert(TruncateUtf8("abc", 32) == "abc");
    assert(TruncateUtf8("abcdef", 3) == "abc");
    // "あ" は 3 バイト（E3 81 82）。途中で切らず文字ごと落とす
    const std::string a = "\xE3\x81\x82";
    assert(TruncateUtf8("x" + a, 3) == "x");
    assert(TruncateUtf8("x" + a, 4) == "x" + a);
    assert(TruncateUtf8(a + a, 5) == a);
    assert(TruncateUtf8(a, 0).empty());
}

void TestIsPrivateIPv4() {
    assert(IsPrivateIPv4(0x0a000001));   // 10.0.0.1
    assert(IsPrivateIPv4(0xac100001));   // 172.16.0.1
    assert(IsPrivateIPv4(0xac1fffff));   // 172.31.255.255
    assert(IsPrivateIPv4(0xc0a80102));   // 192.168.1.2
    assert(!IsPrivateIPv4(0xac0fffff));  // 172.15.255.255
    assert(!IsPrivateIPv4(0xac200000));  // 172.32.0.0
    assert(!IsPrivateIPv4(0x7f000001));  // 127.0.0.1
    assert(!IsPrivateIPv4(0xa9fe0001));  // 169.254.0.1
    assert(!IsPrivateIPv4(0x08080808));  // 8.8.8.8
    assert(!IsPrivateIPv4(0xffffffff));  // 255.255.255.255
    assert(!IsPrivateIPv4(0));
}

void TestRateLimiter() {
    DiscoveryRateLimiter limiter;
    const uint32_t a = 0xc0a80102;
    const uint32_t b = 0xc0a80103;
    for (int i = 0; i < kMaxDiscoveryRepliesPerSecond; ++i) {
        assert(limiter.Allow(a, 1000 + i));
    }
    assert(!limiter.Allow(a, 1500));
    // 別の送り元は別に数える
    assert(limiter.Allow(b, 1500));
    // 1 秒たてば戻る
    assert(limiter.Allow(a, 2000));

    // 覚えておける送り元があふれたら、窓が過ぎたものを捨てて空きを作る。作れなければ断る
    DiscoveryRateLimiter full;
    for (uint32_t i = 0; i < DiscoveryRateLimiter::kMaxTrackedSources; ++i) {
        assert(full.Allow(0x0a000000u + i, 0));
    }
    assert(!full.Allow(0x0b000000u, 500));
    assert(full.Allow(0x0b000000u, 1000));
}

}  // namespace

int main() {
    TestRequestRoundTrip();
    TestRequestRejects();
    TestResponseRoundTrip();
    TestResponseRejects();
    TestTruncateUtf8();
    TestIsPrivateIPv4();
    TestRateLimiter();
    std::printf("test_discovery: ok\n");
    return 0;
}
