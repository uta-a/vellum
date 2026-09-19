#include "discovery_responder.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <windows.h>

#include <chrono>

// mstcpip.h の SDK によっては定義されない（値は Windows の既定で固定）
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

namespace qvdp {

namespace {

// 受信を select でポーリングする間隔。停止要求を拾うまでの上限
constexpr int kPollMs = 200;

int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

}  // namespace

DiscoveryResponder::~DiscoveryResponder() {
    Stop();
}

bool DiscoveryResponder::Start(const DiscoveryResponderOptions& options, std::string* error) {
    if (thread_.joinable()) {
        *error = "discovery responder is already running";
        return false;
    }
    // WSAStartup は参照カウントなので、Server 側の初期化とは独立に対で呼ぶ
    if (!winsockStarted_) {
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
            *error = "WSAStartup failed";
            return false;
        }
        winsockStarted_ = true;
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(options.udpPort);
    if (inet_pton(AF_INET, options.bindAddress.c_str(), &address.sin_addr) != 1) {
        *error = "invalid bind address: " + options.bindAddress;
        return false;
    }

    const SOCKET udp = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (udp == INVALID_SOCKET) {
        *error = "socket failed: " + std::to_string(WSAGetLastError());
        return false;
    }
    // TCP の listen と同じく、他プロセスに同じポートを奪われないよう排他指定にする
    BOOL exclusive = TRUE;
    setsockopt(udp, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive),
               sizeof(exclusive));
    // 返事の送り先が閉じていると、ICMP port unreachable を受けた次の recvfrom が WSAECONNRESET で
    // 失敗する（Windows の UDP の既定動作）。探索では意味がないので止める
    BOOL reportReset = FALSE;
    DWORD returned = 0;
    WSAIoctl(udp, SIO_UDP_CONNRESET, &reportReset, sizeof(reportReset),
             nullptr, 0, &returned, nullptr, nullptr);

    if (bind(udp, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR) {
        *error = "bind failed: " + std::to_string(WSAGetLastError());
        closesocket(udp);
        return false;
    }
    sockaddr_in bound{};
    int boundLength = sizeof(bound);
    if (getsockname(udp, reinterpret_cast<sockaddr*>(&bound), &boundLength) == 0) {
        boundPort_ = ntohs(bound.sin_port);
    } else {
        boundPort_ = options.udpPort;
    }

    options_ = options;
    socket_ = static_cast<uintptr_t>(udp);
    stopRequested_.store(false);
    thread_ = std::thread([this] { ThreadMain(); });
    return true;
}

void DiscoveryResponder::Stop() {
    stopRequested_.store(true);
    if (thread_.joinable()) {
        thread_.join();
    }
    // Start が bind 前に失敗したときなど、受信スレッドを起動していなければここで閉じる
    if (socket_ != static_cast<uintptr_t>(INVALID_SOCKET)) {
        closesocket(static_cast<SOCKET>(socket_));
        socket_ = static_cast<uintptr_t>(INVALID_SOCKET);
    }
    if (winsockStarted_) {
        WSACleanup();
        winsockStarted_ = false;
    }
}

void DiscoveryResponder::ThreadMain() {
    const SOCKET udp = static_cast<SOCKET>(socket_);
    DiscoveryRateLimiter limiter;
    // 問い合わせは 12 バイト固定。大きすぎる datagram は WSAEMSGSIZE で読み捨てる
    uint8_t buffer[64];

    while (!stopRequested_.load()) {
        fd_set readSet;
        FD_ZERO(&readSet);
        FD_SET(udp, &readSet);
        timeval pollTimeout{};
        pollTimeout.tv_sec = 0;
        pollTimeout.tv_usec = kPollMs * 1000;
        const int ready = select(0, &readSet, nullptr, nullptr, &pollTimeout);
        if (ready == SOCKET_ERROR) {
            if (errorCallback_) {
                errorCallback_("discovery: select failed: " + std::to_string(WSAGetLastError()) +
                               "; no longer answering\n");
            }
            break;
        }
        if (ready == 0) {
            continue;
        }

        sockaddr_in peer{};
        int peerLength = sizeof(peer);
        const int received = recvfrom(udp, reinterpret_cast<char*>(buffer), sizeof(buffer), 0,
                                      reinterpret_cast<sockaddr*>(&peer), &peerLength);
        if (received == SOCKET_ERROR || peer.sin_family != AF_INET || peer.sin_port == 0) {
            continue;  // 大きすぎる datagram・一時的なエラー等。黙って次を待つ
        }
        const uint32_t peerIp = ntohl(peer.sin_addr.s_addr);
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
        const std::vector<uint8_t> reply =
            BuildDiscoveryResponse(nonce, options_.tcpPort, options_.serverName);
        // 送れなくても次の問い合わせで返すだけなので、エラーは見ない
        sendto(udp, reinterpret_cast<const char*>(reply.data()), static_cast<int>(reply.size()), 0,
               reinterpret_cast<const sockaddr*>(&peer), peerLength);
    }

    // 所有スレッド（このスレッド）でソケットを閉じる
    closesocket(udp);
    socket_ = static_cast<uintptr_t>(INVALID_SOCKET);
}

std::string LocalComputerName() {
    wchar_t name[256];
    DWORD length = static_cast<DWORD>(sizeof(name) / sizeof(name[0]));
    if (!GetComputerNameExW(ComputerNameDnsHostname, name, &length) || length == 0) {
        return std::string();
    }
    const int bytes =
        WideCharToMultiByte(CP_UTF8, 0, name, static_cast<int>(length), nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) {
        return std::string();
    }
    std::string utf8(static_cast<size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, name, static_cast<int>(length), utf8.data(), bytes, nullptr,
                        nullptr);
    return utf8;
}

}  // namespace qvdp
