#include "lan_discovery.h"

#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <random>
#include <vector>

#include "discovery_protocol.h"
#include "log.h"

namespace {

using Clock = std::chrono::steady_clock;

// 問い合わせの間隔
constexpr auto kRequestInterval = std::chrono::seconds(2);
// 返事を待つ poll の上限。停止・SetActive(false) を拾うまでの時間でもある
constexpr int kPollMs = 200;
// 1 回に問い合わせを送る宛先の上限（255.255.255.255 とサブネットのブロードキャスト）
constexpr size_t kMaxDestinations = 8;

// 255.255.255.255 と、上がっている IPv4 インターフェース（ループバック以外）のうち
// プライベート範囲のサブネットのブロードキャストアドレス（ホストバイトオーダー）
std::vector<uint32_t> BroadcastDestinations() {
    std::vector<uint32_t> destinations = {0xffffffffu};
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) {
        return destinations;
    }
    for (ifaddrs* ifa = list; ifa != nullptr && destinations.size() < kMaxDestinations; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr == nullptr || ifa->ifa_addr->sa_family != AF_INET || ifa->ifa_broadaddr == nullptr ||
            ifa->ifa_broadaddr->sa_family != AF_INET) {
            continue;
        }
        if ((ifa->ifa_flags & IFF_UP) == 0 || (ifa->ifa_flags & IFF_BROADCAST) == 0 ||
            (ifa->ifa_flags & IFF_LOOPBACK) != 0) {
            continue;
        }
        const uint32_t broadcast =
            ntohl(reinterpret_cast<const sockaddr_in*>(ifa->ifa_broadaddr)->sin_addr.s_addr);
        if (!qvdp::IsPrivateIPv4(broadcast) ||
            std::find(destinations.begin(), destinations.end(), broadcast) != destinations.end()) {
            continue;
        }
        destinations.push_back(broadcast);
    }
    freeifaddrs(list);
    return destinations;
}

// 問い合わせを宛先すべてに送る。どれかが送れなかったら false（logFailure なら理由をログに出す）
bool SendRequests(int fd, uint32_t nonce, bool logFailure) {
    const std::vector<uint8_t> request = qvdp::BuildDiscoveryRequest(nonce);
    bool allSent = true;
    for (const uint32_t destination : BroadcastDestinations()) {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(qvdp::kDiscoveryPort);
        address.sin_addr.s_addr = htonl(destination);
        const ssize_t sent = sendto(fd, request.data(), request.size(), 0,
                                    reinterpret_cast<const sockaddr*>(&address), sizeof(address));
        if (sent != static_cast<ssize_t>(request.size())) {
            allSent = false;
            if (logFailure) {
                LOGW("lan discovery: send to %s failed: %s", qvdp::FormatIPv4(destination).c_str(),
                     strerror(errno));
            }
        }
    }
    return allSent;
}

int OpenSocket() {
    const int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        LOGW("lan discovery: socket failed: %s", strerror(errno));
        return -1;
    }
    int one = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one)) != 0) {
        LOGW("lan discovery: SO_BROADCAST failed: %s", strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

}  // namespace

bool LanDiscovery::Init() {
    thread_ = std::thread(&LanDiscovery::ThreadMain, this);
    return true;
}

void LanDiscovery::Shutdown() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
    }
    wake_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
}

void LanDiscovery::SetActive(bool active) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (active_ == active) {
            return;
        }
        active_ = active;
        if (!active) {
            hasReply_ = false;
        }
    }
    LOGI("lan discovery: %s", active ? "searching (UDP broadcast)" : "stopped");
    wake_.notify_all();
}

bool LanDiscovery::TakeReply(ConnectionEndpoint* endpoint) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!hasReply_) {
        return false;
    }
    *endpoint = reply_;
    hasReply_ = false;
    return true;
}

std::vector<DiscoveredHost> LanDiscovery::Hosts() const {
    const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                              Clock::now().time_since_epoch())
                              .count();
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<DiscoveredHost> active;
    for (const DiscoveredHost& h : hosts_) {
        if (nowMs - h.lastSeenMs <= 12000) {
            active.push_back(h);
        }
    }
    return active;
}

void LanDiscovery::ThreadMain() {
    std::mt19937 random(std::random_device{}());
    int fd = -1;
    uint32_t nonce = 0;
    bool nonceValid = false;
    bool loggedSendFailure = false;
    Clock::time_point nextSend = Clock::now();
    std::string lastFound;

    for (;;) {
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (stop_) {
                break;
            }
            if (!active_) {
                // 止まっている間はソケットを閉じて待つ（次に動き出したらすぐ問い合わせる）
                if (fd >= 0) {
                    close(fd);
                    fd = -1;
                }
                nonceValid = false;
                loggedSendFailure = false;
                lastFound.clear();
                wake_.wait(lock, [this] { return stop_ || active_; });
                nextSend = Clock::now();
                continue;
            }
        }

        if (fd < 0) {
            fd = OpenSocket();
            if (fd < 0) {
                std::unique_lock<std::mutex> lock(mutex_);
                wake_.wait_for(lock, kRequestInterval, [this] { return stop_ || !active_; });
                continue;
            }
        }

        const Clock::time_point now = Clock::now();
        if (now >= nextSend) {
            // 返事の取り違えを防ぐため、問い合わせのたびに nonce を変える
            nonce = static_cast<uint32_t>(random());
            nonceValid = true;
            // Wi-Fi が切れている間などは毎回失敗するので、ログは探索を始めてから最初の失敗だけ
            if (!SendRequests(fd, nonce, !loggedSendFailure)) {
                loggedSendFailure = true;
            }
            nextSend = now + kRequestInterval;
        }

        const auto untilNext = std::chrono::duration_cast<std::chrono::milliseconds>(nextSend - Clock::now()).count();
        pollfd pfd{fd, POLLIN, 0};
        const int ready = poll(&pfd, 1, static_cast<int>(std::clamp<int64_t>(untilNext, 0, kPollMs)));
        if (ready <= 0 || (pfd.revents & POLLIN) == 0) {
            continue;
        }

        // 溜まっている datagram を読む（ソケットは非ブロッキング）。LAN の第三者に送り続けられても停止要求に
        // すぐ応じられるよう、1 回の poll あたりの件数には上限を設け、残りは次の poll で読む
        constexpr int kMaxDatagramsPerPoll = 32;
        for (int count = 0; count < kMaxDatagramsPerPoll; ++count) {
            uint8_t buffer[qvdp::kMaxDiscoveryResponseSize + 1];
            sockaddr_in peer{};
            socklen_t peerLength = sizeof(peer);
            const ssize_t received =
                recvfrom(fd, buffer, sizeof(buffer), 0, reinterpret_cast<sockaddr*>(&peer), &peerLength);
            if (received < 0) {
                break;  // EAGAIN（読み切った）か一時的なエラー
            }
            if (!nonceValid || peer.sin_family != AF_INET) {
                continue;
            }
            const uint32_t peerIp = ntohl(peer.sin_addr.s_addr);
            if (!qvdp::IsPrivateIPv4(peerIp)) {
                continue;
            }
            qvdp::DiscoveryResponse response;
            if (!qvdp::ParseDiscoveryResponse(buffer, static_cast<size_t>(received), nonce, &response)) {
                continue;
            }
            ConnectionEndpoint found;
            found.host = qvdp::FormatIPv4(peerIp);
            found.port = response.tcpPort;
            const std::string key = found.host + ":" + std::to_string(found.port);
            if (key != lastFound) {
                lastFound = key;
                LOGI("lan discovery: found %s (%s)", key.c_str(), response.name.c_str());
            }
            const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      Clock::now().time_since_epoch())
                                      .count();
            std::lock_guard<std::mutex> lock(mutex_);
            if (active_) {
                reply_ = found;
                hasReply_ = true;
                // 期限切れ（12 秒超）のホストを掃除してから追加・更新する
                hosts_.erase(std::remove_if(hosts_.begin(), hosts_.end(),
                                            [nowMs](const DiscoveredHost& h) {
                                                return nowMs - h.lastSeenMs > 12000;
                                            }),
                             hosts_.end());
                bool updated = false;
                for (DiscoveredHost& h : hosts_) {
                    if (h.host == found.host && h.port == found.port) {
                        h.name = response.name;
                        h.osKind = response.osKind;
                        h.lastSeenMs = nowMs;
                        updated = true;
                        break;
                    }
                }
                if (!updated && hosts_.size() < 8) {
                    hosts_.push_back({found.host, found.port, response.name, response.osKind, nowMs});
                }
            }
        }
    }

    if (fd >= 0) {
        close(fd);
    }
}
