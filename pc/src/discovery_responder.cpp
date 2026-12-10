#include "discovery_responder.h"

#include <chrono>

#include "platform/net_socket.h"
#include "platform/os_util.h"

namespace qvdp {

namespace {

// 受信をポーリングする間隔。停止要求を拾うまでの上限
constexpr int kPollMs = 200;

int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

}  // namespace

DiscoveryResponder::~DiscoveryResponder() { Stop(); }

bool DiscoveryResponder::Start(const DiscoveryResponderOptions& options, std::string* error) {
    if (thread_.joinable()) {
        *error = "discovery responder is already running";
        return false;
    }

    uint16_t boundPort = 0;
    const net::SocketHandle udp =
        net::CreateUdpBoundSocket(options.bindAddress, options.udpPort, &boundPort, error);
    if (udp == net::kInvalidSocket) {
        return false;
    }

    boundPort_ = boundPort;
    options_ = options;
    socket_ = udp;
    stopRequested_.store(false);
    thread_ = std::thread([this] { ThreadMain(); });
    return true;
}

void DiscoveryResponder::Stop() {
    stopRequested_.store(true);
    if (thread_.joinable()) {
        thread_.join();
    }
    // Start がスレッド起動前に失敗したときなど、受信スレッドが閉じていなければここで閉じる
    if (socket_ != net::kInvalidSocket) {
        net::CloseSocket(socket_);
        socket_ = net::kInvalidSocket;
    }
}

void DiscoveryResponder::ThreadMain() {
    const net::SocketHandle udp = socket_;
    DiscoveryRateLimiter limiter;
    // 問い合わせは 12 バイト固定。大きすぎる datagram は読み捨てる
    uint8_t buffer[64];

    while (!stopRequested_.load()) {
        int sockErr = 0;
        const int ready = net::PollReadable(udp, kPollMs, &sockErr);
        if (ready < 0) {
            if (errorCallback_) {
                errorCallback_("discovery: select failed: " + std::to_string(sockErr) +
                               "; no longer answering\n");
            }
            break;
        }
        if (ready == 0) {
            continue;
        }

        uint32_t peerIp = 0;
        uint16_t peerPort = 0;
        const int received =
            net::RecvFromIPv4(udp, buffer, sizeof(buffer), &peerIp, &peerPort, &sockErr);
        if (received < 0) {
            continue;  // 大きすぎる datagram・一時的なエラー等。黙って次を待つ
        }
        const bool loopbackPeer = (peerIp & 0xff000000u) == 0x7f000000u;
        if (!IsPrivateIPv4(peerIp) && !(options_.allowLoopbackPeers && loopbackPeer)) {
            continue;
        }
        uint32_t nonce = 0;
        if (!ParseDiscoveryRequest(buffer, static_cast<size_t>(received), &nonce)) {
            continue;
        }
        if (!limiter.Allow(peerIp, NowMs())) {
            continue;
        }
        std::vector<uint8_t> reply =
            BuildDiscoveryResponse(nonce, options_.tcpPort, options_.serverName);
        // reserved[0]（オフセット 13）に OS 種別を載せる（docs/redesign-spec.md。旧クライアントは無視）
        if (reply.size() >= 16) {
            reply[13] = LocalOsKind();
        }
        // 送れなくても次の問い合わせで返すだけなので、エラーは見ない
        net::SendToIPv4(udp, reply.data(), reply.size(), peerIp, peerPort);
    }

    // 所有スレッド（このスレッド）でソケットを閉じる
    net::CloseSocket(udp);
    socket_ = net::kInvalidSocket;
}

}  // namespace qvdp
