// LAN 探索の待ち受け（DiscoveryResponder）の UDP 往復を確認する。
// 127.0.0.1 の空きポートだけを使い、LAN へのブロードキャストは送らない
#undef NDEBUG
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include <cassert>
#include <cstdio>
#include <string>
#include <vector>

#include "discovery_responder.h"

using namespace qvdp;

namespace {

// 問い合わせを 1 つ送り、最大 timeoutMs 待って返事を受け取る。受け取れなければ -1
int Exchange(SOCKET client, const sockaddr_in& target, const std::vector<uint8_t>& request,
             uint8_t* reply, int replySize, int timeoutMs) {
    const int sent = sendto(client, reinterpret_cast<const char*>(request.data()),
                            static_cast<int>(request.size()), 0,
                            reinterpret_cast<const sockaddr*>(&target), sizeof(target));
    assert(sent == static_cast<int>(request.size()));
    fd_set readSet;
    FD_ZERO(&readSet);
    FD_SET(client, &readSet);
    timeval timeout{};
    timeout.tv_sec = timeoutMs / 1000;
    timeout.tv_usec = (timeoutMs % 1000) * 1000;
    if (select(0, &readSet, nullptr, nullptr, &timeout) != 1) {
        return -1;
    }
    return recvfrom(client, reinterpret_cast<char*>(reply), replySize, 0, nullptr, nullptr);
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

    const SOCKET client = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    assert(client != INVALID_SOCKET);
    sockaddr_in target{};
    target.sin_family = AF_INET;
    target.sin_port = htons(responder.BoundPort());
    inet_pton(AF_INET, "127.0.0.1", &target.sin_addr);

    uint8_t reply[128];
    int received = Exchange(client, target, BuildDiscoveryRequest(0xabcdef01), reply, sizeof(reply), 2000);
    assert(received > 0);
    DiscoveryResponse parsed;
    assert(ParseDiscoveryResponse(reply, static_cast<size_t>(received), 0xabcdef01, &parsed));
    assert(parsed.tcpPort == 9700 && parsed.name == "TEST-PC");

    // 形式が違う問い合わせには答えない
    std::vector<uint8_t> bad = BuildDiscoveryRequest(1);
    bad[4] = 2;
    assert(Exchange(client, target, bad, reply, sizeof(reply), 300) < 0);

    // 同じ送り元へは 1 秒に kMaxDiscoveryRepliesPerSecond 回まで（1 回目は上で使った）
    int answered = 1;
    for (int i = 0; i < kMaxDiscoveryRepliesPerSecond + 2; ++i) {
        if (Exchange(client, target, BuildDiscoveryRequest(100 + i), reply, sizeof(reply), 100) > 0) {
            ++answered;
        }
    }
    assert(answered <= kMaxDiscoveryRepliesPerSecond);

    closesocket(client);
    responder.Stop();
}

void TestLoopbackPeerRejectedByDefault() {
    // 既定（allowLoopbackPeers=false）ではプライベート範囲の送り元にしか答えない
    DiscoveryResponder responder;
    DiscoveryResponderOptions options;
    options.bindAddress = "127.0.0.1";
    options.udpPort = 0;
    options.tcpPort = 9631;
    std::string error;
    assert(responder.Start(options, &error));

    const SOCKET client = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    assert(client != INVALID_SOCKET);
    sockaddr_in target{};
    target.sin_family = AF_INET;
    target.sin_port = htons(responder.BoundPort());
    inet_pton(AF_INET, "127.0.0.1", &target.sin_addr);
    uint8_t reply[128];
    assert(Exchange(client, target, BuildDiscoveryRequest(5), reply, sizeof(reply), 300) < 0);
    closesocket(client);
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
    // テスト側のソケット用（DiscoveryResponder は自分で WSAStartup する）
    WSADATA data{};
    assert(WSAStartup(MAKEWORD(2, 2), &data) == 0);
    TestRoundTrip();
    TestLoopbackPeerRejectedByDefault();
    TestInvalidBindAddress();
    WSACleanup();
    std::printf("test_discovery_responder: ok\n");
    return 0;
}
