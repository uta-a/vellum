#include "net_client.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>

#include "log.h"
#include "third_party/lz4.h"
#include "video_decoder.h"

namespace {

constexpr int kReconnectDelayMs = 1000;
constexpr int kConnectTimeoutMs = 3000;
constexpr int kPollIntervalMs = 200;
constexpr int kIdlePollIntervalMs = 5000;
constexpr int64_t kIdleTimeoutMs = 15000;
constexpr int64_t kSendDeadlineMs = 2000;
constexpr int64_t kStatsIntervalMs = 1000;
constexpr uint64_t kConnectFailureLogInterval = 30;
constexpr int kDecoderQueueTimeoutUs = 5000;

int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

int64_t NowMicros() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

const char* TypeName(uint8_t type) {
    switch (type) {
        case qvdp::kTypeTileBatch: return "tile_batch";
        case qvdp::kTypeHevcFrame: return "hevc_frame";
        case qvdp::kTypeResendReq: return "resend_req";
        case qvdp::kTypeConfig: return "config";
        case qvdp::kTypeTileHashes: return "tile_hashes";
        case qvdp::kTypePing: return "ping";
        case qvdp::kTypePong: return "pong";
        case qvdp::kTypeBatchAck: return "batch_ack";
        case qvdp::kTypeScreenList: return "screen_list";
        case qvdp::kTypeAudioFrame: return "audio_frame";
        default: return "unknown";
    }
}

}  // namespace

bool NetClient::Init(uint32_t maxWidth, uint32_t maxHeight, int maxScreens) {
    maxWidth_ = maxWidth;
    maxHeight_ = maxHeight;
    maxScreens_ = std::clamp(maxScreens, 1, qvdp::kMaxScreens);

    {
        std::lock_guard<std::mutex> lock(screensMutex_);
        screens_.clear();
        screens_[0] = std::make_shared<NetScreen>(0);
        qvdp::ScreenListEntry primary;
        primary.screenId = 0;
        activeScreens_ = {primary};
    }
    activeScreenIds_ = {0};

    if (pipe2(wakeFds_, O_NONBLOCK | O_CLOEXEC) != 0) {
        LOGE("pipe2 failed: %s; the network client stays disabled", strerror(errno));
        wakeFds_[0] = -1;
        wakeFds_[1] = -1;
        return false;
    }
    LOGI("net client: LZ4 %s maxScreens=%d", LZ4_versionString(), maxScreens_);
    available_ = true;
    thread_ = std::thread(&NetClient::ThreadMain, this);
    return true;
}

void NetClient::Shutdown() {
    stop_.store(true, std::memory_order_relaxed);
    Wake();
    if (thread_.joinable()) {
        thread_.join();
    }
    Disconnect();
    for (int& fd : wakeFds_) {
        if (fd >= 0) {
            close(fd);
            fd = -1;
        }
    }
    available_ = false;
}

void NetClient::SetAudioCallback(AudioPacketCallback callback) {
    std::lock_guard<std::mutex> lock(audioMutex_);
    audioCallback_ = std::move(callback);
}

std::shared_ptr<NetClient::NetScreen> NetClient::FindScreen(uint32_t screenId) const {
    std::lock_guard<std::mutex> lock(screensMutex_);
    const auto it = screens_.find(screenId);
    return it != screens_.end() ? it->second : nullptr;
}

std::shared_ptr<NetClient::NetScreen> NetClient::GetOrCreateScreen(uint32_t screenId) {
    std::lock_guard<std::mutex> lock(screensMutex_);
    auto it = screens_.find(screenId);
    if (it != screens_.end()) {
        return it->second;
    }
    auto created = std::make_shared<NetScreen>(screenId);
    screens_[screenId] = created;
    return created;
}

std::vector<qvdp::ScreenListEntry> NetClient::ActiveScreens() const {
    std::lock_guard<std::mutex> lock(screensMutex_);
    return activeScreens_;
}

void NetClient::SetEndpoint(const std::string& host, int port) {
    {
        std::lock_guard<std::mutex> lock(endpointMutex_);
        if (host_ == host && port_ == port) {
            return;
        }
        host_ = host;
        port_ = port;
        endpointSeq_.fetch_add(1, std::memory_order_release);
    }
    if (host.empty()) {
        LOGI("net endpoint cleared; falling back to the still image mode");
    } else {
        LOGI("net endpoint: %s:%d", host.c_str(), port);
    }
    SetLastError("");
    Wake();
}

NetClient::Endpoint NetClient::CurrentEndpoint() const {
    Endpoint endpoint;
    std::lock_guard<std::mutex> lock(endpointMutex_);
    endpoint.seq = endpointSeq_.load(std::memory_order_acquire);
    endpoint.host = host_;
    endpoint.port = port_;
    return endpoint;
}

bool NetClient::Aborted() const {
    return stop_.load(std::memory_order_relaxed) ||
           endpointSeq_.load(std::memory_order_acquire) != sessionSeq_;
}

bool NetClient::TakeUpdate(NetUpdate* update, uint32_t screenId) {
    auto screen = FindScreen(screenId);
    if (!screen) {
        return false;
    }
    std::lock_guard<std::mutex> lock(screen->queueMutex);
    if (!screen->hasConfig) {
        return false;
    }
    for (NetTile& tile : update->tiles) {
        tile.rgba.clear();
        screen->tilePool.push_back(std::move(tile));
    }
    update->tiles.clear();
    update->configSeq = screen->configSeq;
    update->config = screen->queuedConfig;
    update->tiles.swap(screen->pending);
    std::fill(screen->pendingSlot.begin(), screen->pendingSlot.end(), -1);
    return true;
}

bool NetClient::GetConfig(qvdp::ScreenConfig* config, uint32_t screenId) {
    auto screen = FindScreen(screenId);
    if (!screen) {
        return false;
    }
    std::lock_guard<std::mutex> lock(screen->queueMutex);
    if (!screen->hasConfig) {
        return false;
    }
    *config = screen->queuedConfig;
    return true;
}

void NetClient::RequestFullResend() {
    fullResendRequested_.store(true, std::memory_order_relaxed);
    Wake();
}

void NetClient::SetVideoDecoder(VideoDecoder* decoder, int width, int height, uint32_t screenId) {
    auto screen = FindScreen(screenId);
    if (!screen) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(screen->videoMutex);
        screen->videoDecoder = decoder;
        screen->videoDecoderWidth = width;
        screen->videoDecoderHeight = height;
    }
    screen->capsDirty.store(true, std::memory_order_relaxed);
    if (decoder != nullptr) {
        screen->videoDecoderChangedPending.store(true, std::memory_order_relaxed);
    }
    Wake();
}

void NetClient::SetVideoEnabled(bool enabled) {
    if (videoEnabled_.exchange(enabled, std::memory_order_relaxed) == enabled) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(screensMutex_);
        for (auto& kv : screens_) {
            kv.second->capsDirty.store(true, std::memory_order_relaxed);
        }
    }
    Wake();
}

void NetClient::ReportApply(size_t tiles, int64_t micros) {
    appliedTiles_.fetch_add(tiles, std::memory_order_relaxed);
    applyMicros_.fetch_add(static_cast<uint64_t>(micros < 0 ? 0 : micros), std::memory_order_relaxed);
}

void NetClient::ReportLatency(const NetLatency& latency) {
    if (latency.tiles == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(latencyMutex_);
    latency_.Merge(latency);
}

void NetClient::ReportDisplayPeriod(int64_t periodNs) {
    displayPeriodNs_.store(periodNs, std::memory_order_relaxed);
}

void NetClient::ReportVideoFrame(int64_t decodeMicros) {
    decodedVideoFrames_.fetch_add(1, std::memory_order_relaxed);
    videoDecodeMicrosSum_.fetch_add(decodeMicros < 0 ? 0 : decodeMicros, std::memory_order_relaxed);
}

void NetClient::ReportVideoLatency(const NetLatency& latency) {
    if (latency.tiles == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(videoLatencyMutex_);
    videoLatency_.Merge(latency);
}

void NetClient::ReportVideoDecodeError(uint32_t screenId) {
    auto screen = FindScreen(screenId);
    if (!screen) {
        return;
    }
    screen->videoDecodeErrorPending.store(true, std::memory_order_relaxed);
    Wake();
}

const char* NetClient::StatusText() const {
    switch (status_.load(std::memory_order_relaxed)) {
        case kConnecting: return "connecting";
        case kConnected: return "connected";
        default: return "disabled";
    }
}

void NetClient::SetLastError(const std::string& text) {
    std::lock_guard<std::mutex> lock(lastErrorMutex_);
    lastError_ = text;
}

bool NetClient::ConnectedEndpoint(std::string* host, int* port) const {
    if (!Connected()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(connectedMutex_);
    if (connectedHost_.empty()) {
        return false;
    }
    *host = connectedHost_;
    *port = connectedPort_;
    return true;
}

std::string NetClient::LastError() const {
    std::lock_guard<std::mutex> lock(lastErrorMutex_);
    return lastError_;
}

void NetClient::Wake() {
    if (wakeFds_[1] < 0) {
        return;
    }
    const uint8_t byte = 1;
    const ssize_t written = write(wakeFds_[1], &byte, 1);
    (void)written;
}

void NetClient::DrainWake() {
    if (wakeFds_[0] < 0) {
        return;
    }
    uint8_t buffer[64];
    while (read(wakeFds_[0], buffer, sizeof(buffer)) > 0) {
    }
}

void NetClient::WaitIdle(int timeoutMs) {
    if (wakeFds_[0] < 0) {
        return;
    }
    pollfd fd{wakeFds_[0], POLLIN, 0};
    poll(&fd, 1, timeoutMs);
    DrainWake();
}

void NetClient::ThreadMain() {
    uint64_t knownSeq = 0;

    while (!stop_.load(std::memory_order_relaxed)) {
        const Endpoint endpoint = CurrentEndpoint();
        if (endpoint.seq != knownSeq) {
            knownSeq = endpoint.seq;
            connectFailures_ = 0;
            // ホスト切替時は前ホストの画面状態をクリアして混入を防ぐ
            std::lock_guard<std::mutex> lock(screensMutex_);
            for (auto it = screens_.begin(); it != screens_.end();) {
                if (it->first != 0) {
                    it = screens_.erase(it);
                } else {
                    it->second->configValid = false;
                    it->second->configSeenThisSession = false;
                    std::lock_guard<std::mutex> ql(it->second->queueMutex);
                    it->second->hasConfig = false;
                    it->second->pending.clear();
                    ++it;
                }
            }
            qvdp::ScreenListEntry primary;
            primary.screenId = 0;
            activeScreens_ = {primary};
        }
        sessionSeq_ = endpoint.seq;
        if (endpoint.host.empty()) {
            status_.store(kDisabled, std::memory_order_relaxed);
            WaitIdle(kIdlePollIntervalMs);
            continue;
        }

        status_.store(kConnecting, std::memory_order_relaxed);
        if (Connect(endpoint)) {
            connectFailures_ = 0;
            {
                std::lock_guard<std::mutex> lock(connectedMutex_);
                connectedHost_ = endpoint.host;
                connectedPort_ = endpoint.port;
            }
            status_.store(kConnected, std::memory_order_relaxed);
            SetLastError("");
            RunSession();
        } else {
            ++connectFailures_;
        }
        Disconnect();
        status_.store(kConnecting, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(connectedMutex_);
            connectedHost_.clear();
            connectedPort_ = 0;
        }
        reconnectAttempts_.fetch_add(1, std::memory_order_relaxed);

        if (!stop_.load(std::memory_order_relaxed) && CurrentEndpoint().seq == endpoint.seq) {
            WaitIdle(kReconnectDelayMs);
        }
    }
    status_.store(kDisabled, std::memory_order_relaxed);
}

bool NetClient::Connect(const Endpoint& endpoint) {
    const bool logFailure = connectFailures_ % kConnectFailureLogInterval == 0;

    char portText[16];
    snprintf(portText, sizeof(portText), "%d", endpoint.port);

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* results = nullptr;
    const int rc = getaddrinfo(endpoint.host.c_str(), portText, &hints, &results);
    if (rc != 0 || results == nullptr) {
        if (logFailure) {
            LOGW("getaddrinfo %s:%d failed: %s", endpoint.host.c_str(), endpoint.port,
                 rc != 0 ? gai_strerror(rc) : "no address returned");
        }
        SetLastError("connect failed");
        if (results != nullptr) {
            freeaddrinfo(results);
        }
        return false;
    }
    if (Aborted()) {
        freeaddrinfo(results);
        return false;
    }

    for (addrinfo* ai = results; ai != nullptr; ai = ai->ai_next) {
        const int fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC | SOCK_NONBLOCK, ai->ai_protocol);
        if (fd < 0) {
            continue;
        }
        bool ok = connect(fd, ai->ai_addr, ai->ai_addrlen) == 0;
        bool woken = false;
        if (!ok && errno == EINPROGRESS) {
            pollfd fds[2] = {{fd, POLLOUT, 0}, {wakeFds_[0], POLLIN, 0}};
            const int ready = poll(fds, 2, kConnectTimeoutMs);
            DrainWake();
            if (ready > 0 && (fds[0].revents & POLLOUT) != 0) {
                int error = 0;
                socklen_t length = sizeof(error);
                ok = getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) == 0 && error == 0;
                if (!ok) {
                    errno = error;
                }
            } else if (ready > 0 && (fds[1].revents & POLLIN) != 0) {
                woken = true;
            } else if (ready == 0) {
                errno = ETIMEDOUT;
            }
        }
        if (ok) {
            int one = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            socket_ = fd;
            freeaddrinfo(results);
            LOGI("connected to %s:%d", endpoint.host.c_str(), endpoint.port);
            return true;
        }
        close(fd);
        if (woken || Aborted()) {
            freeaddrinfo(results);
            return false;
        }
        SetLastError("connect failed");
        if (logFailure) {
            LOGW("connect %s:%d failed: %s", endpoint.host.c_str(), endpoint.port, strerror(errno));
        }
    }
    freeaddrinfo(results);
    return false;
}

void NetClient::Disconnect() {
    if (socket_ >= 0) {
        close(socket_);
        socket_ = -1;
    }
}

int NetClient::WaitReadable() {
    pollfd fds[2] = {{socket_, POLLIN, 0}, {wakeFds_[0], POLLIN, 0}};
    const int ready = poll(fds, 2, kPollIntervalMs);
    if (ready < 0) {
        if (errno == EINTR) {
            return 0;
        }
        LOGW("poll failed: %s", strerror(errno));
        SetLastError("poll failed");
        return -1;
    }
    DrainWake();
    if (Aborted()) {
        return -1;
    }
    if (!FlushRequests()) {
        return -1;
    }
    LogStats(false);
    if (ready == 0) {
        return 0;
    }
    if ((fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
        LOGI("connection closed by the peer");
        SetLastError("closed by peer");
        return -1;
    }
    return (fds[0].revents & POLLIN) != 0 ? 1 : 0;
}

bool NetClient::ReadExact(void* buffer, size_t size) {
    uint8_t* out = static_cast<uint8_t*>(buffer);
    size_t done = 0;
    int64_t lastProgressMs = NowMs();
    while (done < size) {
        const int ready = WaitReadable();
        if (ready < 0) {
            return false;
        }
        if (ready == 0) {
            if (NowMs() - lastProgressMs > kIdleTimeoutMs) {
                LOGW("no data for %lldms; reconnecting", static_cast<long long>(kIdleTimeoutMs));
                SetLastError("no response");
                return false;
            }
            continue;
        }
        const ssize_t received = recv(socket_, out + done, size - done, 0);
        if (received == 0) {
            LOGI("server closed the connection");
            SetLastError("closed by peer");
            return false;
        }
        if (received < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            LOGW("recv failed: %s", strerror(errno));
            SetLastError("recv failed");
            return false;
        }
        done += static_cast<size_t>(received);
        statsBytes_ += static_cast<uint64_t>(received);
        lastProgressMs = NowMs();
    }
    return true;
}

bool NetClient::SendExact(const void* buffer, size_t size) {
    const uint8_t* in = static_cast<const uint8_t*>(buffer);
    size_t done = 0;
    const int64_t deadlineMs = NowMs() + kSendDeadlineMs;
    while (done < size) {
        const ssize_t sent = send(socket_, in + done, size - done, MSG_NOSIGNAL);
        if (sent > 0) {
            done += static_cast<size_t>(sent);
            continue;
        }
        if (sent < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (Aborted()) {
                return false;
            }
            if (NowMs() >= deadlineMs) {
                LOGW("send stalled for %lldms; dropping the connection",
                     static_cast<long long>(kSendDeadlineMs));
                SetLastError("send stalled");
                return false;
            }
            pollfd fds[2] = {{socket_, POLLOUT, 0}, {wakeFds_[0], POLLIN, 0}};
            if (poll(fds, 2, kPollIntervalMs) < 0 && errno != EINTR) {
                LOGW("poll failed while sending: %s", strerror(errno));
                SetLastError("poll failed");
                return false;
            }
            DrainWake();
            continue;
        }
        LOGW("send failed: %s", strerror(errno));
        SetLastError("send failed");
        return false;
    }
    return true;
}

bool NetClient::FlushRequests() {
    if (socket_ < 0) {
        return true;
    }
    const bool resendAll = fullResendRequested_.exchange(false, std::memory_order_relaxed);
    for (uint32_t sid : activeScreenIds_) {
        auto screen = FindScreen(sid);
        if (!screen) {
            continue;
        }
        if (!SendClientCapsIfNeeded(*screen)) {
            if (resendAll) {
                fullResendRequested_.store(true, std::memory_order_relaxed);
            }
            return false;
        }
        if (screen->videoDecodeErrorPending.exchange(false, std::memory_order_relaxed)) {
            screen->videoSync.Reset();
            if (!SendKeyframeReqIfAllowed(*screen)) {
                return false;
            }
        }
        if (screen->videoDecoderChangedPending.exchange(false, std::memory_order_relaxed)) {
            screen->videoSync.Reset();
            if (!SendKeyframeReqIfAllowed(*screen)) {
                return false;
            }
        }
        if (resendAll && screen->configValid) {
            if (!SendResendRequest(*screen, {})) {
                fullResendRequested_.store(true, std::memory_order_relaxed);
                return false;
            }
        }
    }
    return true;
}

bool NetClient::SendClientCapsIfNeeded(NetScreen& screen) {
    if (!screen.capsDirty.exchange(false, std::memory_order_relaxed)) {
        return true;
    }
    const bool serverHevc = (screen.config.flags & qvdp::kConfigFlagHevcCapable) != 0;
    const bool serverMulti =
        screen.screenId == 0 && (screen.config.flags & qvdp::kConfigFlagMultiScreen) != 0;
    if (!screen.configSeenThisSession || !screen.configValid || (!serverHevc && !serverMulti)) {
        return true;
    }

    bool decoderReady = false;
    {
        std::lock_guard<std::mutex> lock(screen.videoMutex);
        decoderReady = screen.videoDecoder != nullptr &&
                       screen.videoDecoderWidth == screen.config.width &&
                       screen.videoDecoderHeight == screen.config.height;
    }
    const bool videoEnabled = videoEnabled_.load(std::memory_order_relaxed);
    uint32_t desired = (serverHevc && decoderReady && videoEnabled) ? qvdp::kClientCapsHevcDecode : 0;
    const int advertiseScreens = (serverMulti && maxScreens_ > 1) ? maxScreens_ : 0;
    uint32_t effectiveValue = desired;
    if (advertiseScreens > 0) {
        effectiveValue |= qvdp::kClientCapsMultiScreen |
                          (static_cast<uint32_t>(advertiseScreens) << qvdp::kClientCapsMaxScreensShift);
    }
    if (screen.capsSentValid && screen.capsSentValue == effectiveValue) {
        return true;
    }

    if (screen.screenId == 0 && advertiseScreens > 0) {
        qvdp::BuildClientCaps(desired, advertiseScreens, &sendScratch_);
    } else {
        qvdp::BuildClientCaps(desired, &sendScratch_, screen.screenId);
    }
    if (!SendExact(sendScratch_.data(), sendScratch_.size())) {
        screen.capsDirty.store(true, std::memory_order_relaxed);
        return false;
    }
    screen.capsSentValid = true;
    screen.capsSentValue = effectiveValue;
    if (advertiseScreens > 0) {
        multiScreenActive_ = true;
    }
    LOGI("client_caps(s%u) sent: hevc=%d maxScreens=%d", screen.screenId, desired != 0,
         advertiseScreens);
    return true;
}

bool NetClient::SendKeyframeReqIfAllowed(NetScreen& screen) {
    if (!screen.videoSync.ShouldRequestKeyframe(NowMicros())) {
        return true;
    }
    qvdp::BuildKeyframeReq(&sendScratch_, screen.screenId);
    if (!SendExact(sendScratch_.data(), sendScratch_.size())) {
        return false;
    }
    LOGI("keyframe_req(s%u) sent", screen.screenId);
    return true;
}

bool NetClient::SendResendRequest(NetScreen& screen, const std::vector<uint32_t>& tiles) {
    qvdp::BuildResendReq(tiles, screen.configValid ? screen.config.tilesX : 1, &sendScratch_,
                         screen.screenId);
    if (!SendExact(sendScratch_.data(), sendScratch_.size())) {
        return false;
    }
    resendRequests_.fetch_add(1, std::memory_order_relaxed);
    LOGI("resend_req(s%u) sent: count=%zu%s", screen.screenId, tiles.size(),
         tiles.empty() ? " (full screen)" : "");
    return true;
}

void NetClient::RunSession() {
    multiScreenActive_ = false;
    activeScreenIds_ = {0};
    {
        std::lock_guard<std::mutex> lock(screensMutex_);
        qvdp::ScreenListEntry primary;
        primary.screenId = 0;
        activeScreens_ = {primary};
        for (auto it = screens_.begin(); it != screens_.end();) {
            if (it->first != 0) {
                // 再接続時に前回の 2〜3 画面目の古い NetScreen を破棄してリークと古い config 混入を防ぐ
                it = screens_.erase(it);
            } else {
                it->second->videoSync.Reset();
                it->second->capsSentValid = false;
                it->second->configSeenThisSession = false;
                it->second->capsDirty.store(true, std::memory_order_relaxed);
                ++it;
            }
        }
    }

    if (!FlushRequests()) {
        return;
    }
    LogStats(true);

    uint8_t headerBytes[qvdp::kHeaderSize];
    for (;;) {
        if (!ReadExact(headerBytes, sizeof(headerBytes))) {
            return;
        }
        qvdp::PacketHeader header;
        if (!qvdp::ParseHeader(headerBytes, sizeof(headerBytes), &header, &error_,
                               multiScreenActive_)) {
            LOGE("%s; dropping the connection", error_.c_str());
            SetLastError(error_);
            return;
        }

        payload_.resize(header.payloadLen);
        if (header.payloadLen > 0 && !ReadExact(payload_.data(), header.payloadLen)) {
            return;
        }
        packetReceivedMicros_ = NowMicros();
        int queued = 0;
        if (ioctl(socket_, FIONREAD, &queued) == 0 && queued > 0) {
            statsRxQueueMax_ = std::max(statsRxQueueMax_, static_cast<uint64_t>(queued));
        }

        // 接続全体パケット
        if (header.type == qvdp::kTypePing) {
            if (header.screenId != 0) {
                SetLastError("ping with non-zero screen_id");
                return;
            }
            statsPingBytes_ += qvdp::kHeaderSize + header.payloadLen;
            if (!HandlePing(payload_.data(), payload_.size(), header.codec)) {
                return;
            }
            continue;
        }
        if (header.type == qvdp::kTypeScreenList) {
            if (!multiScreenActive_ || header.screenId != 0 || header.codec != qvdp::kCodecRaw) {
                SetLastError("unexpected screen_list");
                return;
            }
            if (!HandleScreenList(payload_.data(), payload_.size())) {
                return;
            }
            continue;
        }
        if (header.type == qvdp::kTypeAudioFrame) {
            if (!HandleAudioFrame(header, payload_.data(), payload_.size())) {
                return;
            }
            continue;
        }

        // 画面ごとパケット: 直近の screen_list に載っていない screen_id は切断（docs/protocol.md）
        if (std::find(activeScreenIds_.begin(), activeScreenIds_.end(), header.screenId) ==
            activeScreenIds_.end()) {
            LOGE("packet type %u for unknown screen_id %u; dropping connection", header.type,
                 header.screenId);
            SetLastError("unknown screen_id");
            return;
        }
        auto screen = FindScreen(header.screenId);
        if (!screen) {
            SetLastError("missing screen slot");
            return;
        }

        bool ok = true;
        switch (header.type) {
            case qvdp::kTypeConfig:
                ok = HandleConfig(*screen, payload_.data(), payload_.size());
                break;
            case qvdp::kTypeTileBatch:
                ok = HandleTileBatch(*screen, payload_.data(), payload_.size(), header.codec,
                                     header.frameSeq);
                break;
            case qvdp::kTypeTileHashes:
                ok = HandleTileHashes(*screen, payload_.data(), payload_.size());
                break;
            case qvdp::kTypeHevcFrame:
                ok = HandleHevcFrame(*screen, header, payload_.data(), payload_.size());
                break;
            default:
                LOGW("ignoring packet type %u (%s) with %u bytes", header.type,
                     TypeName(header.type), header.payloadLen);
                break;
        }
        if (!ok) {
            return;
        }
    }
}

bool NetClient::HandleScreenList(const uint8_t* payload, size_t size) {
    std::vector<qvdp::ScreenListEntry> entries;
    if (!qvdp::ParseScreenList(payload, size, maxScreens_, &entries, &error_)) {
        LOGE("%s; dropping the connection", error_.c_str());
        SetLastError(error_);
        return false;
    }
    bool hasPrimary = false;
    std::vector<uint32_t> ids;
    ids.reserve(entries.size());
    for (const qvdp::ScreenListEntry& e : entries) {
        if (e.screenId == 0) {
            hasPrimary = true;
        }
        if (std::find(ids.begin(), ids.end(), e.screenId) != ids.end()) {
            LOGE("duplicate screen_id %u in screen_list; dropping", e.screenId);
            SetLastError("duplicate screen_id");
            return false;
        }
        ids.push_back(e.screenId);
    }
    if (!hasPrimary) {
        LOGE("screen_list missing screen 0; dropping");
        SetLastError("screen_list missing primary");
        return false;
    }

    for (uint32_t id : ids) {
        GetOrCreateScreen(id);
    }
    activeScreenIds_ = ids;
    {
        std::lock_guard<std::mutex> lock(screensMutex_);
        // 削除された screen_id != 0 の NetScreen を解放して無制限リークを防ぐ
        for (auto it = screens_.begin(); it != screens_.end();) {
            if (it->first != 0 &&
                std::find(ids.begin(), ids.end(), it->first) == ids.end()) {
                it = screens_.erase(it);
            } else {
                ++it;
            }
        }
        activeScreens_ = entries;
    }
    LOGI("screen_list updated: count=%zu", entries.size());
    return true;
}

bool NetClient::HandleConfig(NetScreen& screen, const uint8_t* payload, size_t size) {
    qvdp::ScreenConfig config;
    if (!qvdp::ParseConfig(payload, size, maxWidth_, maxHeight_, &config, &error_)) {
        LOGE("%s; dropping the connection", error_.c_str());
        SetLastError(error_);
        return false;
    }
    if (config.flags != screen.lastConfigFlags || !screen.configSeenThisSession) {
        screen.lastConfigFlags = config.flags;
        screen.capsDirty.store(true, std::memory_order_relaxed);
    }
    screen.configSeenThisSession = true;

    if (screen.configValid && config == screen.config) {
        screen.config.flags = config.flags;
        {
            std::lock_guard<std::mutex> lock(screen.queueMutex);
            screen.queuedConfig.flags = config.flags;
        }
        return SendClientCapsIfNeeded(screen);
    }

    screen.config = config;
    screen.configValid = true;
    const size_t tileCount = config.TileCount();
    screen.tileHashes.assign(tileCount, 0);
    screen.tileValid.assign(tileCount, 0);
    screen.scratch.assign(static_cast<size_t>(config.tileSize) * config.tileSize * 4, 0);
    screen.videoSync.Reset();

    {
        std::lock_guard<std::mutex> lock(screen.queueMutex);
        screen.hasConfig = true;
        ++screen.configSeq;
        screen.queuedConfig = config;
        for (NetTile& tile : screen.pending) {
            tile.rgba.clear();
            screen.tilePool.push_back(std::move(tile));
        }
        screen.pending.clear();
        screen.pendingSlot.assign(tileCount, -1);
    }
    LOGI("config(s%u): %dx%d tile=%d tiles=%dx%d flags=0x%x (seq=%llu)", screen.screenId,
         config.width, config.height, config.tileSize, config.tilesX, config.tilesY, config.flags,
         static_cast<unsigned long long>(screen.configSeq));
    return SendClientCapsIfNeeded(screen);
}

void NetClient::QueueSink::OnTile(int tileX, int tileY, int width, int height, const uint8_t* bgra,
                                  size_t bytes) {
    const size_t index = static_cast<size_t>(tileY) * screen_->config.tilesX + tileX;
    screen_->tileHashes[index] = qvdp::Fnv1a(bgra, bytes);
    screen_->tileValid[index] = 1;
    owner_->PushTile(*screen_, tileX, tileY, width, height, bgra);
}

bool NetClient::HandleTileBatch(NetScreen& screen, const uint8_t* payload, size_t size,
                                uint8_t codec, uint16_t frameSeq) {
    if (!screen.configSeenThisSession || !screen.configValid) {
        LOGE("tile_batch(s%u) before config; dropping the connection", screen.screenId);
        SetLastError("protocol error");
        return false;
    }
    const int64_t start = NowMicros();
    QueueSink sink(this, &screen);
    uint32_t tileCount = 0;
    const bool ok = qvdp::ParseTileBatch(payload, size, codec, screen.config, screen.scratch.data(),
                                         screen.scratch.size(), &sink, &tileCount, &error_);
    statsTileMicros_ += static_cast<uint64_t>(NowMicros() - start);
    if (!ok) {
        LOGE("%s; dropping the connection", error_.c_str());
        SetLastError(error_);
        return false;
    }
    statsTiles_ += tileCount;
    receivedTiles_.fetch_add(tileCount, std::memory_order_relaxed);

    qvdp::BuildBatchAck(frameSeq, &sendScratch_, screen.screenId);
    if (!SendExact(sendScratch_.data(), sendScratch_.size())) {
        return false;
    }
    ++statsAcks_;
    return true;
}

bool NetClient::HandleTileHashes(NetScreen& screen, const uint8_t* payload, size_t size) {
    if (!screen.configSeenThisSession || !screen.configValid) {
        LOGE("tile_hashes(s%u) before config; dropping the connection", screen.screenId);
        SetLastError("protocol error");
        return false;
    }
    const size_t tileCount = screen.tileHashes.size();
    if (!qvdp::ParseTileHashes(payload, size, tileCount, &hashScratch_, &error_)) {
        LOGE("%s; dropping the connection", error_.c_str());
        SetLastError(error_);
        return false;
    }

    std::vector<uint32_t> mismatched;
    for (size_t i = 0; i < tileCount; ++i) {
        if (screen.tileValid[i] == 0 || screen.tileHashes[i] != hashScratch_[i]) {
            mismatched.push_back(static_cast<uint32_t>(i));
        }
    }
    if (mismatched.empty()) {
        return true;
    }
    LOGI("tile_hashes(s%u): %zu/%zu tiles differ", screen.screenId, mismatched.size(), tileCount);
    if (mismatched.size() * 2 > tileCount) {
        mismatched.clear();
    }
    return SendResendRequest(screen, mismatched);
}

bool NetClient::HandlePing(const uint8_t* payload, size_t size, uint8_t codec) {
    uint64_t serverTimeUs = 0;
    if (!qvdp::ParsePing(payload, size, codec, &serverTimeUs, &error_)) {
        LOGE("%s; dropping the connection", error_.c_str());
        SetLastError(error_);
        return false;
    }
    qvdp::BuildPong(serverTimeUs, &sendScratch_);
    if (!SendExact(sendScratch_.data(), sendScratch_.size())) {
        return false;
    }
    ++statsPongs_;
    return true;
}

bool NetClient::HandleAudioFrame(const qvdp::PacketHeader& header, const uint8_t* payload,
                                 size_t size) {
    qvdp::AudioFrameView frame;
    std::string audioErr;
    if (!qvdp::ParseAudioFrame(header, payload, size, &frame, &audioErr)) {
        LOGW("dropping malformed audio_frame: %s", audioErr.c_str());
        return true;
    }
    AudioPacketCallback cb;
    {
        std::lock_guard<std::mutex> lock(audioMutex_);
        cb = audioCallback_;
    }
    if (cb) {
        cb(header.frameSeq, frame.sampleRate, frame.channels, frame.pcm, frame.pcmLen);
    }
    return true;
}

bool NetClient::HandleHevcFrame(NetScreen& screen, const qvdp::PacketHeader& header,
                                const uint8_t* payload, size_t size) {
    if (!screen.configSeenThisSession || !screen.configValid) {
        LOGE("hevc_frame(s%u) before config; dropping the connection", screen.screenId);
        SetLastError("protocol error");
        return false;
    }
    qvdp::HevcFrame frame;
    if (!qvdp::ParseHevcFrame(header, payload, size, screen.config, &frame, &error_)) {
        LOGE("%s; dropping the connection", error_.c_str());
        SetLastError(error_);
        return false;
    }

    bool hasDecoderNow = false;
    {
        std::lock_guard<std::mutex> lock(screen.videoMutex);
        hasDecoderNow = screen.videoDecoder != nullptr &&
                        screen.videoDecoderWidth == screen.config.width &&
                        screen.videoDecoderHeight == screen.config.height;
    }

    if (!hasDecoderNow) {
        LOGW("hevc_frame(s%u) received without decoder; dropping", screen.screenId);
    } else if (!screen.videoSync.AcceptFrame(frame.isIdr)) {
        if (!SendKeyframeReqIfAllowed(screen)) {
            return false;
        }
    } else {
        std::string decodeError;
        bool queued = false;
        bool hasDecoder = false;
        bool timedOut = false;
        screen.videoSync.BeginBackpressure(NowMicros());
        for (;;) {
            bool backpressure = false;
            {
                std::lock_guard<std::mutex> lock(screen.videoMutex);
                VideoDecoder* decoder = (screen.videoDecoder != nullptr &&
                                         screen.videoDecoderWidth == screen.config.width &&
                                         screen.videoDecoderHeight == screen.config.height)
                                            ? screen.videoDecoder
                                            : nullptr;
                if (decoder == nullptr) {
                    hasDecoder = false;
                    break;
                }
                hasDecoder = true;
                queued = decoder->QueueAccessUnit(frame.data, frame.dataLen, packetReceivedMicros_,
                                                  frame.isIdr, kDecoderQueueTimeoutUs, &decodeError);
                backpressure = !queued && decodeError.empty();
            }
            if (!backpressure) {
                break;
            }
            if (Aborted()) {
                return false;
            }
            if (screen.videoSync.BackpressureTimedOut(NowMicros())) {
                timedOut = true;
                break;
            }
        }
        screen.videoSync.EndBackpressure();

        if (!hasDecoder) {
            LOGW("hevc_frame(s%u): decoder replaced while queuing; dropping", screen.screenId);
        } else if (timedOut) {
            LOGW("video_decoder(s%u): input stalled; dropping", screen.screenId);
            screen.videoSync.Reset();
            if (!SendKeyframeReqIfAllowed(screen)) {
                return false;
            }
        } else if (!queued) {
            LOGW("video_decoder(s%u): %s; resetting", screen.screenId, decodeError.c_str());
            {
                std::lock_guard<std::mutex> lock(screen.videoMutex);
                if (screen.videoDecoder != nullptr &&
                    screen.videoDecoderWidth == screen.config.width &&
                    screen.videoDecoderHeight == screen.config.height) {
                    std::string resetError;
                    if (!screen.videoDecoder->Reset(&resetError)) {
                        LOGE("video_decoder(s%u): reset failed: %s", screen.screenId,
                             resetError.c_str());
                    }
                }
            }
            screen.videoSync.Reset();
            if (!SendKeyframeReqIfAllowed(screen)) {
                return false;
            }
        }
    }

    qvdp::BuildBatchAck(header.frameSeq, &sendScratch_, screen.screenId);
    if (!SendExact(sendScratch_.data(), sendScratch_.size())) {
        return false;
    }
    ++statsAcks_;
    return true;
}

void NetClient::PushTile(NetScreen& screen, int tileX, int tileY, int width, int height,
                         const uint8_t* bgra) {
    std::lock_guard<std::mutex> lock(screen.queueMutex);
    const size_t index = static_cast<size_t>(tileY) * screen.config.tilesX + tileX;
    if (index >= screen.pendingSlot.size()) {
        return;
    }
    int32_t slot = screen.pendingSlot[index];
    if (slot < 0) {
        slot = static_cast<int32_t>(screen.pending.size());
        screen.pendingSlot[index] = slot;
        if (screen.tilePool.empty()) {
            screen.pending.emplace_back();
        } else {
            screen.pending.push_back(std::move(screen.tilePool.back()));
            screen.tilePool.pop_back();
        }
    }

    NetTile& tile = screen.pending[static_cast<size_t>(slot)];
    tile.x = tileX;
    tile.y = tileY;
    tile.width = width;
    tile.height = height;
    tile.receivedMicros = packetReceivedMicros_;
    tile.rgba.resize(static_cast<size_t>(width) * height * 4);

    const size_t rowBytes = static_cast<size_t>(width) * 4;
    for (int row = 0; row < height; ++row) {
        const uint8_t* src = bgra + static_cast<size_t>(row) * rowBytes;
        uint8_t* dst = tile.rgba.data() + static_cast<size_t>(height - 1 - row) * rowBytes;
        for (int x = 0; x < width; ++x) {
            dst[x * 4 + 0] = src[x * 4 + 2];
            dst[x * 4 + 1] = src[x * 4 + 1];
            dst[x * 4 + 2] = src[x * 4 + 0];
            dst[x * 4 + 3] = 255;
        }
    }
}

void NetClient::LogStats(bool reset) {
    const int64_t now = NowMs();
    if (reset) {
        nextStatsLogMs_ = now + kStatsIntervalMs;
        statsTiles_ = 0;
        statsBytes_ = 0;
        statsPingBytes_ = 0;
        statsTileMicros_ = 0;
        statsPongs_ = 0;
        statsAcks_ = 0;
        statsRxQueueMax_ = 0;
        appliedTiles_.exchange(0, std::memory_order_relaxed);
        applyMicros_.exchange(0, std::memory_order_relaxed);
        decodedVideoFrames_.exchange(0, std::memory_order_relaxed);
        videoDecodeMicrosSum_.exchange(0, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(latencyMutex_);
            latency_ = NetLatency();
        }
        std::lock_guard<std::mutex> lock(videoLatencyMutex_);
        videoLatency_ = NetLatency();
        return;
    }
    if (now < nextStatsLogMs_) {
        return;
    }
    nextStatsLogMs_ = now + kStatsIntervalMs;

    const uint64_t applied = appliedTiles_.exchange(0, std::memory_order_relaxed);
    const uint64_t applyMicros = applyMicros_.exchange(0, std::memory_order_relaxed);
    NetLatency latency;
    {
        std::lock_guard<std::mutex> lock(latencyMutex_);
        latency = latency_;
        latency_ = NetLatency();
    }
    const uint64_t videoFrames = decodedVideoFrames_.exchange(0, std::memory_order_relaxed);
    const int64_t videoDecodeMicros = videoDecodeMicrosSum_.exchange(0, std::memory_order_relaxed);
    NetLatency videoLatency;
    {
        std::lock_guard<std::mutex> lock(videoLatencyMutex_);
        videoLatency = videoLatency_;
        videoLatency_ = NetLatency();
    }
    if (statsTiles_ == 0 && statsBytes_ == statsPingBytes_ && applied == 0 && latency.tiles == 0 &&
        videoFrames == 0) {
        statsBytes_ = 0;
        statsPingBytes_ = 0;
        statsPongs_ = 0;
        statsAcks_ = 0;
        statsRxQueueMax_ = 0;
        return;
    }

    char latencyText[128];
    if (latency.tiles == 0) {
        snprintf(latencyText, sizeof(latencyText), "latency=-");
    } else {
        const int length = snprintf(latencyText, sizeof(latencyText), "latency_end=%.1f/%.1fms",
                                    latency.EndAverageMs(), static_cast<double>(latency.endMaxMicros) / 1000.0);
        if (latency.displayTiles > 0 && length > 0 && static_cast<size_t>(length) < sizeof(latencyText)) {
            snprintf(latencyText + length, sizeof(latencyText) - static_cast<size_t>(length),
                     " latency_display=%.1f/%.1fms", latency.DisplayAverageMs(),
                     static_cast<double>(latency.displayMaxMicros) / 1000.0);
        }
    }
    char videoText[192] = "";
    if (videoFrames > 0) {
        const double decAverageMs =
            static_cast<double>(videoDecodeMicros) / static_cast<double>(videoFrames) / 1000.0;
        int length = snprintf(videoText, sizeof(videoText), " vfps=%llu dec=%.1fms",
                              static_cast<unsigned long long>(videoFrames), decAverageMs);
        if (videoLatency.tiles > 0 && length > 0 && static_cast<size_t>(length) < sizeof(videoText)) {
            length += snprintf(videoText + length, sizeof(videoText) - static_cast<size_t>(length),
                               " vlatency_end=%.1f/%.1fms", videoLatency.EndAverageMs(),
                               static_cast<double>(videoLatency.endMaxMicros) / 1000.0);
            if (videoLatency.displayTiles > 0 && length > 0 &&
                static_cast<size_t>(length) < sizeof(videoText)) {
                snprintf(videoText + length, sizeof(videoText) - static_cast<size_t>(length),
                         " vlatency_display=%.1f/%.1fms", videoLatency.DisplayAverageMs(),
                         static_cast<double>(videoLatency.displayMaxMicros) / 1000.0);
            }
        }
    }
    const int64_t periodNs = displayPeriodNs_.load(std::memory_order_relaxed);
    const double refreshHz = periodNs > 0 ? 1e9 / static_cast<double>(periodNs) : 0.0;

    LOGI("net(screens=%zu): tiles=%llu/s bytes=%llu/s (%.2fMbps) tile_cpu=%.2fms apply=%.2fms/%llu %s%s "
         "refresh=%.1fHz rxq_max=%lluKB pongs=%llu acks=%llu reconnects=%llu",
         activeScreenIds_.size(), static_cast<unsigned long long>(statsTiles_),
         static_cast<unsigned long long>(statsBytes_), static_cast<double>(statsBytes_) * 8.0 / 1e6,
         static_cast<double>(statsTileMicros_) / 1000.0, static_cast<double>(applyMicros) / 1000.0,
         static_cast<unsigned long long>(applied), latencyText, videoText, refreshHz,
         static_cast<unsigned long long>(statsRxQueueMax_ / 1024),
         static_cast<unsigned long long>(statsPongs_), static_cast<unsigned long long>(statsAcks_),
         static_cast<unsigned long long>(reconnectAttempts_.load(std::memory_order_relaxed)));
    statsTiles_ = 0;
    statsBytes_ = 0;
    statsPingBytes_ = 0;
    statsTileMicros_ = 0;
    statsPongs_ = 0;
    statsAcks_ = 0;
    statsRxQueueMax_ = 0;
}
