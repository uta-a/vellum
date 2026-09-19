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

}  // namespace

int main() {
    TestClassifyHostProperty();
    TestResolveEndpointPriority();
    TestShouldSaveConnection();
    TestSerializeRoundTrip();
    TestParseRejectsBrokenFiles();
    std::printf("test_connection_store: ok\n");
    return 0;
}
