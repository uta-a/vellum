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

constexpr int kReconnectDelayMs = 1000;  // 指数バックオフはしない
constexpr int kConnectTimeoutMs = 3000;
// poll の締切。データが届けば poll はその場で返るので、これはタイルの反映を遅らせない。
// 停止・再送要求は wake パイプで起こすので、締切で拾うのは無通信の検出と統計ログだけ
constexpr int kPollIntervalMs = 200;
// 接続先が未設定の間は poll するだけ無駄なので長めに待つ（SetEndpoint が wake で起こす）
constexpr int kIdlePollIntervalMs = 5000;
// tile_hashes が 5 秒ごとに来るので、これだけ何も届かなければ相手が落ちたとみなす
constexpr int64_t kIdleTimeoutMs = 15000;
// 送信が進まないまま放置するとシャットダウンの join が止まるので、全体の締切を設ける
constexpr int64_t kSendDeadlineMs = 2000;
constexpr int64_t kStatsIntervalMs = 1000;
// 相手が落ちている間、1 秒ごとの接続失敗ログで logcat を埋めないよう間引く
constexpr uint64_t kConnectFailureLogInterval = 30;
// VideoDecoder::QueueAccessUnit の 1 回あたりの待ち。mutex_ で入出力を直列化しているクラスなので
// 短く保ち、レンダースレッドの DequeueOutputFrame を長く止めない（video_decoder.h の前提）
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
        default: return "unknown";
    }
}

}  // namespace

bool NetClient::Init(uint32_t maxWidth, uint32_t maxHeight) {
    maxWidth_ = maxWidth;
    maxHeight_ = maxHeight;
    // poll を抜けさせるための自己パイプ。接続先変更・停止・再送要求で 1 バイト書く
    if (pipe2(wakeFds_, O_NONBLOCK | O_CLOEXEC) != 0) {
        LOGE("pipe2 failed: %s; the network client stays disabled", strerror(errno));
        wakeFds_[0] = -1;
        wakeFds_[1] = -1;
        return false;
    }
    LOGI("net client: LZ4 %s", LZ4_versionString());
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
    // スレッド停止後に残っている fd をすべて閉じる
    Disconnect();
    for (int& fd : wakeFds_) {
        if (fd >= 0) {
            close(fd);
            fd = -1;
        }
    }
    available_ = false;
}

void NetClient::SetEndpoint(const std::string& host, int port) {
    {
        std::lock_guard<std::mutex> lock(endpointMutex_);
        if (host_ == host && port_ == port) {
            return;
        }
        host_ = host;
        port_ = port;
        // seq も同じロックの中で進め、受信スレッドが host/port と seq をずれた組で読まないようにする
        endpointSeq_.fetch_add(1, std::memory_order_release);
    }
    if (host.empty()) {
        LOGI("net endpoint cleared; falling back to the still image mode");
    } else {
        LOGI("net endpoint: %s:%d", host.c_str(), port);
    }
    // 状態表示（HUD）用。接続先が変わったので、前の相手のエラーは持ち越さない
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

bool NetClient::TakeUpdate(NetUpdate* update) {
    std::lock_guard<std::mutex> lock(queueMutex_);
    if (!hasConfig_) {
        return false;
    }
    // 前フレームで渡したバッファを回収してから入れ替える。タイルごとの確保をここで断ち切る
    for (NetTile& tile : update->tiles) {
        tile.rgba.clear();
        tilePool_.push_back(std::move(tile));
    }
    update->tiles.clear();
    update->configSeq = configSeq_;
    update->config = queuedConfig_;
    update->tiles.swap(pending_);
    std::fill(pendingSlot_.begin(), pendingSlot_.end(), -1);
    return true;
}

bool NetClient::GetConfig(qvdp::ScreenConfig* config) {
    std::lock_guard<std::mutex> lock(queueMutex_);
    if (!hasConfig_) {
        return false;
    }
    *config = queuedConfig_;
    return true;
}

void NetClient::RequestFullResend() {
    fullResendRequested_.store(true, std::memory_order_relaxed);
    Wake();
}

void NetClient::SetVideoDecoder(VideoDecoder* decoder, int width, int height) {
    {
        std::lock_guard<std::mutex> lock(videoMutex_);
        videoDecoder_ = decoder;
        videoDecoderWidth_ = width;
        videoDecoderHeight_ = height;
    }
    // デコーダの用意ができた・使えなくなった・解像度が変わったので、client_caps を再評価する
    capsDirty_.store(true, std::memory_order_relaxed);
    if (decoder != nullptr) {
        // 新しく用意されたデコーダは、次に渡すアクセスユニットが isIdr=true であることを前提とする
        // （video_decoder.h の契約）。videoSync_ を IDR 待ちに戻して keyframe_req を送る
        videoDecoderChangedPending_.store(true, std::memory_order_relaxed);
    }
    Wake();
}

void NetClient::SetVideoEnabled(bool enabled) {
    {
        std::lock_guard<std::mutex> lock(videoMutex_);
        if (videoEnabled_ == enabled) {
            return;
        }
        videoEnabled_ = enabled;
    }
    capsDirty_.store(true, std::memory_order_relaxed);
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

void NetClient::ReportVideoDecodeError() {
    videoDecodeErrorPending_.store(true, std::memory_order_relaxed);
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
    // パイプが詰まっている＝既に起こす予定があるので、書けなくても構わない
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
            // 状態表示（HUD）用。繋がった以上、以前のエラーはもう「直近」ではない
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

        // 切断しても config と最後の画面はそのまま残す（描画側は最後のフレームを出し続ける）。
        // 同じ config で繋ぎ直せば HandleConfig 側が無視するので、再接続で黒画面を挟まない。
        // 保留中のタイルも今の config のものなのでそのまま残す

        // 接続先が変わっていれば待たずに繋ぎ直す。同じ相手なら 1 秒おきに再接続する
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
    // getaddrinfo は中断できないが、接続先は LAN の IP かホスト名なので長くはブロックしない
    const int rc = getaddrinfo(endpoint.host.c_str(), portText, &hints, &results);
    if (rc != 0 || results == nullptr) {
        if (logFailure) {
            // rc == 0 でも結果が空なら gai_strerror(0) が "Success" になってしまうので分ける
            LOGW("getaddrinfo %s:%d failed: %s", endpoint.host.c_str(), endpoint.port,
                 rc != 0 ? gai_strerror(rc) : "no address returned");
        }
        SetLastError("connect failed");
        if (results != nullptr) {
            freeaddrinfo(results);
        }
        return false;
    }
    // 名前解決の間に停止要求や接続先変更が入っているかもしれない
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
                // 停止・接続先変更で起こされただけ。errno は接続の失敗理由ではない
                woken = true;
            } else if (ready == 0) {
                errno = ETIMEDOUT;
            }
        }
        if (ok) {
            // クライアントが送るのは pong・batch_ack・resend_req だけで、どれも小さい。
            // Nagle で未 ACK のデータがある間まとめて待たされると、pong の RTT・batch_ack・再送要求が
            // そのぶん遅れる（batch_ack が遅れるとサーバーは次のフレームを送れない）
            int one = 1;
            if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) != 0) {
                LOGW("TCP_NODELAY failed: %s; pong may be delayed by Nagle", strerror(errno));
            }
            // SO_RCVBUF は変えない（カーネルの自動調整に任せる）。小さく固定すると帯域が頭打ちになり、
            // キーフレームの転送が延びる。受信スレッドが追いついていればバッファは空のままなので、
            // 大きさ自体は遅延にならない。溜まっているかどうかは統計ログの rxq_max で見る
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
    // TCP は境界を保たないので、1 パケットぶんが揃うまで部分受信を繰り返し読む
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
    // 送信バッファが詰まったまま戻らないと Shutdown の join が止まるので、締切を切って諦める
    const int64_t deadlineMs = NowMs() + kSendDeadlineMs;
    while (done < size) {
        // MSG_NOSIGNAL: 相手が閉じた後の send で SIGPIPE を受けてプロセスごと落ちないようにする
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
    if (!SendClientCapsIfNeeded()) {
        return false;
    }
    // レンダースレッド（DequeueOutputFrame）がデコーダのエラーを検出し、Reset した後に伝える。
    // 入力側（QueueAccessUnit）のエラーは HandleHevcFrame が直接処理するので、ここでは出力側だけ
    if (videoDecodeErrorPending_.exchange(false, std::memory_order_relaxed)) {
        videoSync_.Reset();
        if (!SendKeyframeReqIfAllowed()) {
            return false;
        }
    }
    // レンダースレッド（SetVideoDecoder）が新しいデコーダを用意した直後に伝える。
    // そのデコーダへの最初の入力は isIdr=true である必要があるので、IDR 待ちに戻る
    if (videoDecoderChangedPending_.exchange(false, std::memory_order_relaxed)) {
        videoSync_.Reset();
        if (!SendKeyframeReqIfAllowed()) {
            return false;
        }
    }
    if (!fullResendRequested_.exchange(false, std::memory_order_relaxed)) {
        return true;
    }
    if (SendResendRequest({})) {
        return true;
    }
    // 送れなかった要求は繋ぎ直した後にもう一度送る（要求を落としたまま回り続けない）
    fullResendRequested_.store(true, std::memory_order_relaxed);
    return false;
}

bool NetClient::SendClientCapsIfNeeded() {
    if (!capsDirty_.exchange(false, std::memory_order_relaxed)) {
        return true;
    }
    // config のflags bit0（サーバーが hevc_frame を送れる）を見たときだけ送る。
    // 立っていないサーバーは無視するとはいえ、送る意味が無いので送らない
    // configValid_ は前の接続の config でも立っているので、この接続で config を受けるまでは送らない
    // （サーバーは config を送る前に届いた client_caps を、flags を立てる前のものとして無視する）
    if (!configSeenThisSession_ || !configValid_ ||
        (config_.flags & qvdp::kConfigFlagHevcCapable) == 0) {
        return true;
    }

    bool decoderReady = false;
    bool videoEnabled = true;
    {
        std::lock_guard<std::mutex> lock(videoMutex_);
        decoderReady = videoDecoder_ != nullptr && videoDecoderWidth_ == config_.width &&
                      videoDecoderHeight_ == config_.height;
        videoEnabled = videoEnabled_;
    }
    const uint32_t desired = (decoderReady && videoEnabled) ? qvdp::kClientCapsHevcDecode : 0;
    if (capsSentValid_ && capsSentValue_ == desired) {
        return true;
    }

    qvdp::BuildClientCaps(desired, &sendScratch_);
    if (!SendExact(sendScratch_.data(), sendScratch_.size())) {
        // 送れなかった値は繋ぎ直した後にもう一度送る（能力の通知を落としたまま回り続けない）
        capsDirty_.store(true, std::memory_order_relaxed);
        return false;
    }
    capsSentValid_ = true;
    capsSentValue_ = desired;
    LOGI("client_caps sent: hevc_decode=%d", desired != 0);
    return true;
}

bool NetClient::SendKeyframeReqIfAllowed() {
    if (!videoSync_.ShouldRequestKeyframe(NowMicros())) {
        return true;
    }
    qvdp::BuildKeyframeReq(&sendScratch_);
    if (!SendExact(sendScratch_.data(), sendScratch_.size())) {
        return false;
    }
    LOGI("keyframe_req sent");
    return true;
}

bool NetClient::SendResendRequest(const std::vector<uint32_t>& tiles) {
    qvdp::BuildResendReq(tiles, configValid_ ? config_.tilesX : 1, &sendScratch_);
    if (!SendExact(sendScratch_.data(), sendScratch_.size())) {
        return false;
    }
    resendRequests_.fetch_add(1, std::memory_order_relaxed);
    LOGI("resend_req sent: count=%zu%s", tiles.size(), tiles.empty() ? " (full screen)" : "");
    return true;
}

void NetClient::RunSession() {
    // 接続直後は IDR 待ちに戻る（docs/protocol.md 同期規則）。client_caps も繋ぎ直すたびに送り直す
    // （サーバーは前の接続で受け取った値を覚えていない）
    videoSync_.Reset();
    capsSentValid_ = false;
    configSeenThisSession_ = false;
    capsDirty_.store(true, std::memory_order_relaxed);
    // 復帰直後に接続した場合でも、最初の tile_batch を待たずにキーフレームを要求できるようにする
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
        if (!qvdp::ParseHeader(headerBytes, sizeof(headerBytes), &header, &error_)) {
            LOGE("%s; dropping the connection", error_.c_str());
            SetLastError(error_);
            return;
        }

        payload_.resize(header.payloadLen);
        if (header.payloadLen > 0 && !ReadExact(payload_.data(), header.payloadLen)) {
            return;
        }
        // 遅延の起点。パケットを読み終えた時刻をタイルに付けて、表示までの時間を測る
        packetReceivedMicros_ = NowMicros();
        int queued = 0;
        if (ioctl(socket_, FIONREAD, &queued) == 0 && queued > 0) {
            statsRxQueueMax_ = std::max(statsRxQueueMax_, static_cast<uint64_t>(queued));
        }

        bool ok = true;
        switch (header.type) {
            case qvdp::kTypeConfig:
                ok = HandleConfig(payload_.data(), payload_.size());
                break;
            case qvdp::kTypeTileBatch:
                ok = HandleTileBatch(payload_.data(), payload_.size(), header.codec, header.frameSeq);
                break;
            case qvdp::kTypeTileHashes:
                ok = HandleTileHashes(payload_.data(), payload_.size());
                break;
            case qvdp::kTypePing:
                statsPingBytes_ += qvdp::kHeaderSize + header.payloadLen;
                ok = HandlePing(payload_.data(), payload_.size(), header.codec);
                break;
            case qvdp::kTypeHevcFrame:
                ok = HandleHevcFrame(header, payload_.data(), payload_.size());
                break;
            default:
                // 将来の型は読み飛ばす。payload は上限内なので安全
                LOGW("ignoring packet type %u (%s) with %u bytes", header.type, TypeName(header.type),
                     header.payloadLen);
                break;
        }
        if (!ok) {
            return;
        }
    }
}

bool NetClient::HandleConfig(const uint8_t* payload, size_t size) {
    qvdp::ScreenConfig config;
    if (!qvdp::ParseConfig(payload, size, maxWidth_, maxHeight_, &config, &error_)) {
        LOGE("%s; dropping the connection", error_.c_str());
        SetLastError(error_);
        return false;
    }
    // flags（サーバーが hevc_frame を送れるか）は画面構成の同一判定に含めないので、
    // 構成が同じでも変わることがある。client_caps の再評価はここで必ず捉える
    if (config.flags != lastConfigFlags_ || !configSeenThisSession_) {
        lastConfigFlags_ = config.flags;
        capsDirty_.store(true, std::memory_order_relaxed);
    }
    configSeenThisSession_ = true;

    // 同じ内容の config は無視する。再接続のたびに作り直すと画面が一瞬黒くなるうえ、
    // サーバーが config を連投してきた場合に swapchain の作り直しが止まらなくなる
    if (configValid_ && config == config_) {
        config_.flags = config.flags;
        std::lock_guard<std::mutex> lock(queueMutex_);
        queuedConfig_.flags = config.flags;
        return true;
    }

    config_ = config;
    configValid_ = true;
    const size_t tileCount = config.TileCount();
    tileHashes_.assign(tileCount, 0);
    tileValid_.assign(tileCount, 0);
    scratch_.assign(static_cast<size_t>(config.tileSize) * config.tileSize * 4, 0);
    // 画面構成が変わったので、動画モードも IDR 待ちに戻る（docs/protocol.md 同期規則）
    videoSync_.Reset();

    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        hasConfig_ = true;
        ++configSeq_;
        queuedConfig_ = config;
        // 前の構成で積んだタイルは座標の意味が変わるので捨てる
        for (NetTile& tile : pending_) {
            tile.rgba.clear();
            tilePool_.push_back(std::move(tile));
        }
        pending_.clear();
        pendingSlot_.assign(tileCount, -1);
    }
    LOGI("config: %dx%d tile=%d tiles=%dx%d flags=0x%x (seq=%llu)", config.width, config.height,
         config.tileSize, config.tilesX, config.tilesY, config.flags,
         static_cast<unsigned long long>(configSeq_));
    return true;
}

void NetClient::QueueSink::OnTile(int tileX, int tileY, int width, int height, const uint8_t* bgra,
                                  size_t bytes) {
    // ハッシュは仕様どおり「タイルの生バイト列」＝ BGRA のまま、RGBA へ直す前に取る
    const size_t index = static_cast<size_t>(tileY) * owner_->config_.tilesX + tileX;
    owner_->tileHashes_[index] = qvdp::Fnv1a(bgra, bytes);
    owner_->tileValid_[index] = 1;
    owner_->PushTile(tileX, tileY, width, height, bgra);
}

bool NetClient::HandleTileBatch(const uint8_t* payload, size_t size, uint8_t codec, uint16_t frameSeq) {
    if (!configValid_) {
        LOGE("tile_batch before config; dropping the connection");
        SetLastError("protocol error");
        return false;
    }
    const int64_t start = NowMicros();
    QueueSink sink(this);
    uint32_t tileCount = 0;
    const bool ok = qvdp::ParseTileBatch(payload, size, codec, config_, scratch_.data(), scratch_.size(),
                                         &sink, &tileCount, &error_);
    statsTileMicros_ += static_cast<uint64_t>(NowMicros() - start);
    if (!ok) {
        LOGE("%s; dropping the connection", error_.c_str());
        SetLastError(error_);
        return false;
    }
    statsTiles_ += tileCount;
    receivedTiles_.fetch_add(tileCount, std::memory_order_relaxed);

    // 流量制御。サーバーは未確認の tile_batch が 2 フレーム分残っている間は次を送らないので、
    // 描画を待たずにこのスレッドから返す。展開の後に返すので、こちらの処理が追いつかないときも
    // サーバーは送りを控える。送れなければセッションを終える（pong と同じ扱い）
    qvdp::BuildBatchAck(frameSeq, &sendScratch_);
    if (!SendExact(sendScratch_.data(), sendScratch_.size())) {
        return false;
    }
    ++statsAcks_;
    return true;
}

bool NetClient::HandleTileHashes(const uint8_t* payload, size_t size) {
    if (!configValid_) {
        LOGE("tile_hashes before config; dropping the connection");
        SetLastError("protocol error");
        return false;
    }
    const size_t tileCount = tileHashes_.size();
    if (!qvdp::ParseTileHashes(payload, size, tileCount, &hashScratch_, &error_)) {
        LOGE("%s; dropping the connection", error_.c_str());
        SetLastError(error_);
        return false;
    }

    std::vector<uint32_t> mismatched;
    for (size_t i = 0; i < tileCount; ++i) {
        // まだ受け取っていないタイルも取りこぼしとして再要求する
        if (tileValid_[i] == 0 || tileHashes_[i] != hashScratch_[i]) {
            mismatched.push_back(static_cast<uint32_t>(i));
        }
    }
    if (mismatched.empty()) {
        return true;
    }
    LOGI("tile_hashes: %zu/%zu tiles differ", mismatched.size(), tileCount);
    // 大半が食い違うなら個別に並べるより全画面再送のほうが小さい
    if (mismatched.size() * 2 > tileCount) {
        mismatched.clear();
    }
    // 再要求したタイルのハッシュはそのまま残す。届かなければ次の tile_hashes でまた要求する
    return SendResendRequest(mismatched);
}

bool NetClient::HandlePing(const uint8_t* payload, size_t size, uint8_t codec) {
    uint64_t serverTimeUs = 0;
    if (!qvdp::ParsePing(payload, size, codec, &serverTimeUs, &error_)) {
        LOGE("%s; dropping the connection", error_.c_str());
        SetLastError(error_);
        return false;
    }
    // レンダースレッドを待たずにここで返す。RTT に描画のフレーム待ちを混ぜない
    qvdp::BuildPong(serverTimeUs, &sendScratch_);
    if (!SendExact(sendScratch_.data(), sendScratch_.size())) {
        return false;
    }
    ++statsPongs_;
    return true;
}

bool NetClient::HandleHevcFrame(const qvdp::PacketHeader& header, const uint8_t* payload, size_t size) {
    if (!configValid_) {
        LOGE("hevc_frame before config; dropping the connection");
        SetLastError("protocol error");
        return false;
    }
    qvdp::HevcFrame frame;
    if (!qvdp::ParseHevcFrame(header, payload, size, config_, &frame, &error_)) {
        LOGE("%s; dropping the connection", error_.c_str());
        SetLastError(error_);
        return false;
    }

    // decoder の有無は videoSync_ の状態を変える前に確かめる（AcceptFrame は waitingForIdr_ を
    // 更新してしまうので、デコーダが無いフレームには適用しない。デコードできず捨てるフレームで
    // IDR 待ちを外してしまうと、後でデコーダが用意できたときに非 IDR フレームを先頭として渡す
    // ことになり video_decoder.h の契約に違反する）
    bool hasDecoderNow = false;
    {
        std::lock_guard<std::mutex> lock(videoMutex_);
        hasDecoderNow = videoDecoder_ != nullptr && videoDecoderWidth_ == config_.width &&
                       videoDecoderHeight_ == config_.height;
    }

    if (!hasDecoderNow) {
        // client_caps を送っていない・送り直す前・decoder の差し替え中などの短い過渡期以外は
        // 来ないはずだが、来た場合はデコードできないので捨てる（batch_ack は返す）
        LOGW("hevc_frame received but no video decoder is ready; dropping the frame");
    } else if (!videoSync_.AcceptFrame(frame.isIdr)) {
        // IDR 待ちの間に IDR 以外を受けた。捨てて keyframe_req を検討する
        if (!SendKeyframeReqIfAllowed()) {
            return false;
        }
    } else {
        // decoder の取得（ポインタの読み出し）と QueueAccessUnit の呼び出しは videoMutex_ を
        // 保持したまま行う。これにより SetVideoDecoder(nullptr, 0, 0) が videoMutex_ を取れた
        // 時点で、この呼び出しが進行中でないことが保証される（main.cpp は decoder.Shutdown() の
        // 前に必ず SetVideoDecoder(nullptr, 0, 0) を呼ぶ）。
        // 投入が詰まっている間（背圧）は受信スレッドで待つが、1 回ごとにロックを取り直して
        // ポインタを読み直し、null になっていたら（decoder の差し替え中）このフレームを捨てる。
        // その間 batch_ack を返さないことでサーバー側に背圧をかける（docs/protocol.md）が、
        // 詰まったまま kBackpressureTimeoutMicros（video_sync.h、200ms 目安）を過ぎたら諦めて
        // フレームを捨て、IDR 待ちに戻って keyframe_req を送る。これでセッション停止中などに
        // 受信スレッドが ping/pong・生存確認（tile_hashes 等）を長時間止めないようにする
        std::string decodeError;
        bool queued = false;
        bool hasDecoder = false;
        bool timedOut = false;
        videoSync_.BeginBackpressure(NowMicros());
        for (;;) {
            bool backpressure = false;
            {
                std::lock_guard<std::mutex> lock(videoMutex_);
                VideoDecoder* decoder = (videoDecoder_ != nullptr && videoDecoderWidth_ == config_.width &&
                                         videoDecoderHeight_ == config_.height)
                                            ? videoDecoder_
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
            if (videoSync_.BackpressureTimedOut(NowMicros())) {
                timedOut = true;
                break;
            }
        }
        videoSync_.EndBackpressure();

        if (!hasDecoder) {
            // 背圧の途中でデコーダが差し替えられた（もう使われていない）。捨てて keyframe_req は
            // 出さない。差し替え後の新デコーダは videoDecoderChangedPending_ 側で IDR 待ちに戻る
            LOGW("hevc_frame: video decoder was replaced while queuing; dropping the frame");
        } else if (timedOut) {
            LOGW("video_decoder: input stalled; dropping the frame");
            videoSync_.Reset();
            if (!SendKeyframeReqIfAllowed()) {
                return false;
            }
        } else if (!queued) {
            // 本物のデコーダエラー。作り直して IDR 待ちに戻り、keyframe_req で復旧を試みる。
            // Reset も videoMutex_ を保持したまま呼ぶ（QueueAccessUnit と同じ理由）。この間に
            // decoder が差し替えられていたら（もう使われていないので）何もしない
            LOGW("video_decoder: %s; resetting", decodeError.c_str());
            {
                std::lock_guard<std::mutex> lock(videoMutex_);
                if (videoDecoder_ != nullptr && videoDecoderWidth_ == config_.width &&
                    videoDecoderHeight_ == config_.height) {
                    std::string resetError;
                    if (!videoDecoder_->Reset(&resetError)) {
                        LOGE("video_decoder: reset failed: %s", resetError.c_str());
                    }
                }
            }
            videoSync_.Reset();
            if (!SendKeyframeReqIfAllowed()) {
                return false;
            }
        }
    }

    // デコーダへの投入を試みた（成功・失敗・デコーダ未準備・タイムアウトのいずれか）直後に返す。
    // デコード完了は待たない
    qvdp::BuildBatchAck(header.frameSeq, &sendScratch_);
    if (!SendExact(sendScratch_.data(), sendScratch_.size())) {
        return false;
    }
    ++statsAcks_;
    return true;
}

void NetClient::PushTile(int tileX, int tileY, int width, int height, const uint8_t* bgra) {
    std::lock_guard<std::mutex> lock(queueMutex_);
    const size_t index = static_cast<size_t>(tileY) * config_.tilesX + tileX;
    if (index >= pendingSlot_.size()) {
        return;
    }
    // 同じタイルが 2 回来たら新しい方で置き換える。保留キューは最大でも画面 1 枚ぶんに収まる
    int32_t slot = pendingSlot_[index];
    if (slot < 0) {
        slot = static_cast<int32_t>(pending_.size());
        pendingSlot_[index] = slot;
        if (tilePool_.empty()) {
            pending_.emplace_back();
        } else {
            // レンダースレッドから返ってきたバッファを使い回し、タイルごとの確保をなくす
            pending_.push_back(std::move(tilePool_.back()));
            tilePool_.pop_back();
        }
    }

    NetTile& tile = pending_[static_cast<size_t>(slot)];
    tile.x = tileX;
    tile.y = tileY;
    tile.width = width;
    tile.height = height;
    // 同じタイルを置き換えたときは新しい方の時刻にする（表示されるのは新しい内容なので）
    tile.receivedMicros = packetReceivedMicros_;
    tile.rgba.resize(static_cast<size_t>(width) * height * 4);

    // BGRA・上から下の行順で届くので、RGBA・GL のテクスチャ行順（下から上）へ 1 回の走査で直す。
    // GL_EXT_texture_format_BGRA8888 があっても GL_BGRA_EXT を TexSubImage2D の format に使えるのは
    // テクスチャの内部フォーマットが GL_BGRA_EXT のときだけで、OpenXR の swapchain は
    // GL_SRGB8_ALPHA8 / GL_RGBA8 なので使えない。よって受信スレッド側で並べ替える
    const size_t rowBytes = static_cast<size_t>(width) * 4;
    for (int row = 0; row < height; ++row) {
        const uint8_t* src = bgra + static_cast<size_t>(row) * rowBytes;
        uint8_t* dst = tile.rgba.data() + static_cast<size_t>(height - 1 - row) * rowBytes;
        for (int x = 0; x < width; ++x) {
            dst[x * 4 + 0] = src[x * 4 + 2];
            dst[x * 4 + 1] = src[x * 4 + 1];
            dst[x * 4 + 2] = src[x * 4 + 0];
            // デスクトップキャプチャのアルファは信用できないので不透明に固定する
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
    // 何も動いていない間はログを埋めない（1 秒ごとの ping だけでは出さない）
    if (statsTiles_ == 0 && statsBytes_ == statsPingBytes_ && applied == 0 && latency.tiles == 0 &&
        videoFrames == 0) {
        statsBytes_ = 0;
        statsPingBytes_ = 0;
        statsPongs_ = 0;
        statsAcks_ = 0;
        statsRxQueueMax_ = 0;
        return;
    }

    // latency_end は受信から xrEndFrame まで、latency_display は受信から predictedDisplayTime まで
    // （どちらもタイルごとの平均/最大）。display は時計を揃えられないときは出さない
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
    // vfps はデコード完了した動画フレーム数（毎秒）、dec は受信からデコード完了までの平均。
    // vlatency_end / vlatency_display は latency_end / latency_display と同じ定義を動画フレームに適用したもの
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

    // tile_cpu は展開・ハッシュ・RGBA 変換（受信スレッド）、apply は GL へのアップロード（レンダースレッド）。
    // rxq_max はパケットを読み終えた時点でカーネルに残っていた未読バイト数の最大（追いつけていれば 0 付近）。
    // acks は返した batch_ack の数（受け取った tile_batch・hevc_frame のパケット数と同じ）
    LOGI("net: tiles=%llu/s bytes=%llu/s (%.2fMbps) tile_cpu=%.2fms apply=%.2fms/%llu tiles %s%s "
         "refresh=%.1fHz rxq_max=%lluKB pongs=%llu acks=%llu reconnect_attempts=%llu",
         static_cast<unsigned long long>(statsTiles_), static_cast<unsigned long long>(statsBytes_),
         static_cast<double>(statsBytes_) * 8.0 / 1e6, static_cast<double>(statsTileMicros_) / 1000.0,
         static_cast<double>(applyMicros) / 1000.0, static_cast<unsigned long long>(applied), latencyText,
         videoText, refreshHz, static_cast<unsigned long long>(statsRxQueueMax_ / 1024),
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
