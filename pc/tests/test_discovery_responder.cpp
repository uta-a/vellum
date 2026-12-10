// LAN 探索の待ち受け（DiscoveryResponder）の UDP 往復を確認する（Win / Mac 共通）。
// 127.0.0.1 の空きポートだけを使い、LAN へのブロードキャストは送らない
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <string>
#include <vector>

#include "discovery_responder.h"
#include "platform/net_socket.h"

using namespace qvdp;

namespace {

constexpr uint32_t kLoopbackIp = 0x7f000001u;

int Exchange(net::SocketHandle client, uint16_t targetPort, const std::vector<uint8_t>& request,
             uint8_t* reply, size_t replySize, int timeoutMs) {
    assert(net::SendToIPv4(client, request.data(), request.size(), kLoopbackIp, targetPort));
    int err = 0;
    if (net::PollReadable(client, timeoutMs, &err) != 1) {
        return -1;
    }
    return net::RecvFromIPv4(client, reply, replySize, nullptr, nullptr, &err);
}

void TestRoundTrip() {
    DiscoveryResponder responder;
    DiscoveryResponderOptions options;
    options.bindAddress = "127.0.0.1";
    options.udpPort = 0;
    options.tcpPort = 9700;
    options.serverName = "TEST-PC";
    options.allowLoopbackPeers = true;
    std::string error;
    assert(responder.Start(options, &error));
    assert(responder.BoundPort() != 0);

    uint16_t clientPort = 0;
    const net::SocketHandle client =
        net::CreateUdpBoundSocket("127.0.0.1", 0, &clientPort, &error);
    assert(client != net::kInvalidSocket);

    uint8_t reply[128];
    const int received = Exchange(client, responder.BoundPort(), BuildDiscoveryRequest(0xabcdef01),
                                  reply, sizeof(reply), 2000);
    assert(received > 0);
    DiscoveryResponse parsed;
    assert(ParseDiscoveryResponse(reply, static_cast<size_t>(received), 0xabcdef01, &parsed));
    assert(parsed.tcpPort == 9700 && parsed.name == "TEST-PC");

    // 形式が違う問い合わせには答えない
    std::vector<uint8_t> bad = BuildDiscoveryRequest(1);
    bad[4] = 2;
    assert(Exchange(client, responder.BoundPort(), bad, reply, sizeof(reply), 300) < 0);

    // 同じ送り元へは 1 秒に kMaxDiscoveryRepliesPerSecond 回まで（1 回目は上で使った）
    int answered = 1;
    for (int i = 0; i < kMaxDiscoveryRepliesPerSecond + 2; ++i) {
        if (Exchange(client, responder.BoundPort(), BuildDiscoveryRequest(100 + i), reply,
                     sizeof(reply), 100) > 0) {
            ++answered;
        }
    }
    assert(answered <= kMaxDiscoveryRepliesPerSecond);

    net::CloseSocket(client);
    responder.Stop();
}

void TestLoopbackPeerRejectedByDefault() {
    DiscoveryResponder responder;
    DiscoveryResponderOptions options;
    options.bindAddress = "127.0.0.1";
    options.udpPort = 0;
    options.tcpPort = 9631;
    std::string error;
    assert(responder.Start(options, &error));

    uint16_t clientPort = 0;
    const net::SocketHandle client =
        net::CreateUdpBoundSocket("127.0.0.1", 0, &clientPort, &error);
    assert(client != net::kInvalidSocket);
    uint8_t reply[128];
    assert(Exchange(client, responder.BoundPort(), BuildDiscoveryRequest(5), reply, sizeof(reply),
                    300) < 0);
    net::CloseSocket(client);
    responder.Stop();
}

void TestInvalidBindAddress() {
    DiscoveryResponder responder;
    DiscoveryResponderOptions options;
    options.bindAddress = "not-an-address";
    options.udpPort = 0;
    std::string error;
    assert(!responder.Start(options, &error));
    assert(!error.empty());
}

}  // namespace

int main() {
    assert(net::EnsureInit());
    TestRoundTrip();
    TestLoopbackPeerRejectedByDefault();
    TestInvalidBindAddress();
    std::printf("test_discovery_responder: ok\n");
    return 0;
}
