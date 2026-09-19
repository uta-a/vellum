// 接続先の決め方（setprop の明示値 > 保存値 > 既定）と保存形式（connection.txt）を、Android なしでホスト上から検証する
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <string>

#include "connection_store.h"

namespace {

void TestClassifyHostProperty() {
    assert(ClassifyHostProperty("") == HostProperty::kUnset);
    assert(ClassifyHostProperty("none") == HostProperty::kStillImage);
    assert(ClassifyHostProperty("127.0.0.1") == HostProperty::kExplicit);
    assert(ClassifyHostProperty("192.168.1.4") == HostProperty::kExplicit);
    assert(ClassifyHostProperty("my-pc.local") == HostProperty::kExplicit);
    assert(ClassifyHostProperty("fe80::1") == HostProperty::kExplicit);
    // ホストに現れない文字（空白・シェルの記号など）は不正
    assert(ClassifyHostProperty("192.168.1.4 ") == HostProperty::kInvalid);
    assert(ClassifyHostProperty("a;b") == HostProperty::kInvalid);
    assert(ClassifyHostProperty("host/path") == HostProperty::kInvalid);
    assert(ClassifyHostProperty(std::string(300, 'a')) == HostProperty::kInvalid);
}

void TestResolveEndpointPriority() {
    const ConnectionEndpoint saved{"192.168.1.4", 9700};

    // 明示値は保存値より優先し、ポートは debug.vellum.port を使う
    ResolvedEndpoint r = ResolveEndpoint("10.0.0.5", 9631, &saved);
    assert(r.host == "10.0.0.5" && r.port == 9631 && r.explicitHost);

    // 空なら保存値（ホストとポートの組）
    r = ResolveEndpoint("", 9631, &saved);
    assert(r.host == "192.168.1.4" && r.port == 9700 && !r.explicitHost);

    // 空で保存も無ければ既定（ポートは debug.vellum.port）
    r = ResolveEndpoint("", 9631, nullptr);
    assert(r.host == kDefaultHost && r.port == 9631 && !r.explicitHost);
    r = ResolveEndpoint("", 9000, nullptr);
    assert(r.host == kDefaultHost && r.port == 9000);

    // "none" と不正な値は静止画モード（保存値には落とさない）
    r = ResolveEndpoint("none", 9631, &saved);
    assert(r.host.empty() && !r.explicitHost);
    r = ResolveEndpoint("bad host", 9631, &saved);
    assert(r.host.empty() && !r.explicitHost);
}

void TestShouldSaveConnection() {
    const ConnectionEndpoint saved{"192.168.1.4", 9631};

    ResolvedEndpoint r = ResolveEndpoint("192.168.1.4", 9631, &saved);
    assert(!ShouldSaveConnection(r, &saved));  // 同じなら書き直さない
    assert(ShouldSaveConnection(r, nullptr));  // 保存が無ければ保存する

    r = ResolveEndpoint("127.0.0.1", 9631, &saved);  // USB に戻す
    assert(ShouldSaveConnection(r, &saved));
    r = ResolveEndpoint("192.168.1.4", 9632, &saved);  // ポートだけ変わった
    assert(ShouldSaveConnection(r, &saved));

    // 明示値でないもの（空・none・不正）は保存しない
    assert(!ShouldSaveConnection(ResolveEndpoint("", 9631, nullptr), nullptr));
    assert(!ShouldSaveConnection(ResolveEndpoint("", 9631, &saved), &saved));
    assert(!ShouldSaveConnection(ResolveEndpoint("none", 9631, &saved), &saved));
    assert(!ShouldSaveConnection(ResolveEndpoint("a;b", 9631, &saved), &saved));
}

void TestSerializeRoundTrip() {
    const ConnectionEndpoint original{"192.168.1.4", 9631};
    const std::string text = SerializeConnection(original);
    assert(text.find("version=1\n") != std::string::npos);
    ConnectionEndpoint parsed;
    assert(ParseConnection(text, &parsed));
    assert(parsed == original);

    // CRLF・前後の空白・未知のキーも読める
    assert(ParseConnection("version=1\r\nhost= 10.0.0.2 \r\nport=9000\r\nextra=1\r\n", &parsed));
    assert(parsed.host == "10.0.0.2" && parsed.port == 9000);
}

void TestParseRejectsBrokenFiles() {
    const ConnectionEndpoint keep{"keep", 1234};
    const char* const broken[] = {
        "",
        "garbage",
        "host=192.168.1.4\nport=9631\n",                   // version なし
        "version=2\nhost=192.168.1.4\nport=9631\n",        // 知らない版
        "version=1\nport=9631\n",                          // host なし
        "version=1\nhost=192.168.1.4\n",                   // port なし
        "version=1\nhost=\nport=9631\n",                   // host が空
        "version=1\nhost=none\nport=9631\n",               // 静止画モードは保存値にしない
        "version=1\nhost=a;rm -rf\nport=9631\n",           // 不正な文字
        "version=1\nhost=192.168.1.4\nport=0\n",           // 範囲外
        "version=1\nhost=192.168.1.4\nport=65536\n",       // 範囲外
        "version=1\nhost=192.168.1.4\nport=-1\n",          // 符号
        "version=1\nhost=192.168.1.4\nport=0x10\n",        // 16 進
        "version=1\nhost=192.168.1.4\nport=9631abc\n",     // 後ろのゴミ
        "version=1\nhost=192.168.1.4\nport=99999999999\n",  // 桁あふれ
    };
    for (const char* text : broken) {
        ConnectionEndpoint out = keep;
        assert(!ParseConnection(text, &out));
        assert(out == keep);  // 失敗したら out は変えない
    }
}

LanDiscoveryInput Unconnected(const ConnectionEndpoint& base, int64_t nowMs) {
    LanDiscoveryInput input;
    input.base = base;
    input.nowMs = nowMs;
    return input;
}

LanDiscoveryInput WithReply(LanDiscoveryInput input, const ConnectionEndpoint& reply) {
    input.hasReply = true;
    input.reply = reply;
    return input;
}

LanDiscoveryInput ConnectedTo(LanDiscoveryInput input, const ConnectionEndpoint& to) {
    input.connected = true;
    input.connectedTo = to;
    return input;
}

void TestLanNoSearchForExplicitOrStillImage() {
    LanEndpointSelector selector;
    LanDiscoveryInput input = Unconnected({"10.0.0.5", 9631}, 0);
    input.hostExplicit = true;
    // 明示値のときは探索せず、返事が来ても明示値のまま
    LanDiscoveryDecision d = selector.Update(WithReply(input, {"192.168.1.4", 9631}));
    assert(!d.search && !d.save && d.target == input.base);

    // 静止画モード（host が空）も探索しない
    d = selector.Update(WithReply(Unconnected({"", 9631}, 0), {"192.168.1.4", 9631}));
    assert(!d.search && d.target.host.empty());
}

void TestLanSearchSwitchAndSave() {
    LanEndpointSelector selector;
    const ConnectionEndpoint usb{kDefaultHost, kDefaultPort};
    const ConnectionEndpoint found{"192.168.1.4", 9700};

    // つながっていない間は探索し、保存値 / 既定（USB）へつなぎ続ける
    LanDiscoveryDecision d = selector.Update(Unconnected(usb, 0));
    assert(d.search && !d.save && d.target == usb);

    // 返事が来たら、その送り元 IP と TCP ポートへ切り替える
    d = selector.Update(WithReply(Unconnected(usb, 500), found));
    assert(d.search && !d.save && d.target == found);

    // つながったら探索を止めて保存する
    d = selector.Update(ConnectedTo(Unconnected(usb, 1000), found));
    assert(!d.search && d.save && d.target == found);

    // 保存値が base になったら候補は外れ、以後は保存しない
    d = selector.Update(ConnectedTo(Unconnected(found, 1500), found));
    assert(!d.search && !d.save && d.target == found);

    // 切断されたら探索を再開する（接続先は保存値のまま）
    d = selector.Update(Unconnected(found, 2000));
    assert(d.search && !d.save && d.target == found);
}

void TestLanSavedAddressChanged() {
    // 保存値（前の PC の IP）につながらず、探索で別のアドレスが見つかったら切り替えて保存し直す
    LanEndpointSelector selector;
    const ConnectionEndpoint saved{"192.168.1.4", 9631};
    const ConnectionEndpoint moved{"192.168.1.9", 9631};
    LanDiscoveryDecision d = selector.Update(Unconnected(saved, 0));
    assert(d.search && d.target == saved);
    d = selector.Update(WithReply(Unconnected(saved, 500), moved));
    assert(d.target == moved);
    d = selector.Update(ConnectedTo(Unconnected(saved, 1000), moved));
    assert(d.save && d.target == moved);

    // 返事が保存値と同じなら切り替えない
    LanEndpointSelector same;
    d = same.Update(WithReply(Unconnected(saved, 0), saved));
    assert(d.search && !d.save && d.target == saved);
}

// PC が複数あって返事が交互に届いても、試している候補の待ち時間中は差し替えない
void TestLanCandidateNotReplacedDuringGrace() {
    LanEndpointSelector selector;
    const ConnectionEndpoint usb{kDefaultHost, kDefaultPort};
    const ConnectionEndpoint first{"192.168.1.4", 9631};
    const ConnectionEndpoint second{"192.168.1.5", 9631};
    LanDiscoveryDecision d = selector.Update(WithReply(Unconnected(usb, 0), first));
    assert(d.target == first);
    d = selector.Update(WithReply(Unconnected(usb, 1000), second));
    assert(d.target == first);
    d = selector.Update(ConnectedTo(Unconnected(usb, 2000), first));
    assert(d.target == first);
}

void TestLanCandidateGiveUp() {
    LanEndpointSelector selector;
    const ConnectionEndpoint usb{kDefaultHost, kDefaultPort};
    const ConnectionEndpoint found{"192.168.1.4", 9631};
    LanDiscoveryDecision d = selector.Update(WithReply(Unconnected(usb, 0), found));
    assert(d.target == found);
    // 同じ返事が続いても待ち時間は延ばさない
    d = selector.Update(WithReply(Unconnected(usb, kLanCandidateConnectGraceMs - 1), found));
    assert(d.target == found);
    // つながらないまま待ち時間を過ぎたら USB に戻る
    d = selector.Update(WithReply(Unconnected(usb, kLanCandidateConnectGraceMs), found));
    assert(d.search && d.target == usb);
    // しばらくはその返事を無視する
    d = selector.Update(WithReply(Unconnected(usb, kLanCandidateConnectGraceMs + 2000), found));
    assert(d.target == usb);
    // 別の送り元の返事は受け付ける
    LanEndpointSelector other = selector;
    d = other.Update(WithReply(Unconnected(usb, kLanCandidateConnectGraceMs + 2000), {"192.168.1.5", 9631}));
    assert(d.target.host == "192.168.1.5");
    // 無視する時間が過ぎたらまた試す
    const int64_t retry = kLanCandidateConnectGraceMs + kLanCandidateRetryAfterMs;
    d = selector.Update(WithReply(Unconnected(usb, retry), found));
    assert(d.target == found);
}

void TestLanConnectedStopsSearch() {
    // USB（base）でつながっている間は探索せず、返事が来ても切り替えない
    LanEndpointSelector selector;
    const ConnectionEndpoint usb{kDefaultHost, kDefaultPort};
    LanDiscoveryDecision d = selector.Update(WithReply(ConnectedTo(Unconnected(usb, 0), usb), {"192.168.1.4", 9631}));
    assert(!d.search && !d.save && d.target == usb);
    d = selector.Update(Unconnected(usb, 500));
    assert(d.search && d.target == usb);

    // 明示値に変わったら候補は捨てる
    d = selector.Update(WithReply(Unconnected(usb, 1000), {"192.168.1.4", 9631}));
    assert(d.target.host == "192.168.1.4");
    LanDiscoveryInput input = Unconnected({"10.0.0.5", 9631}, 1500);
    input.hostExplicit = true;
    d = selector.Update(input);
    assert(!d.search && d.target.host == "10.0.0.5");
    d = selector.Update(Unconnected(usb, 2000));
    assert(d.target == usb);
}

}  // namespace

int main() {
    TestClassifyHostProperty();
    TestResolveEndpointPriority();
    TestShouldSaveConnection();
    TestSerializeRoundTrip();
    TestParseRejectsBrokenFiles();
    TestLanNoSearchForExplicitOrStillImage();
    TestLanSearchSwitchAndSave();
    TestLanSavedAddressChanged();
    TestLanCandidateNotReplacedDuringGrace();
    TestLanCandidateGiveUp();
    TestLanConnectedStopsSearch();
    std::printf("test_connection_store: ok\n");
    return 0;
}
