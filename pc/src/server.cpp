#include "server.h"

// winsock2.h は windows.h より先に include する必要がある
#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <chrono>
#include <cstdio>

namespace qvdp {
namespace {

constexpr uintptr_t kInvalidSocket = ~static_cast<uintptr_t>(0);  // INVALID_SOCKET

// 送受信のタイムアウト。Quest がスリープしたり Wi-Fi が切れたときに、
// ここで止まったままにならないようにする
constexpr int kIoTimeoutMs = 5000;

// WaitForClient が accept をブロックせずポーリングする間隔。Stop() を取りこぼさないための上限
constexpr int kAcceptPollMs = 200;

// 削除済みの screen_id 宛てに届いて捨てるパケットの payload の上限。その画面の grid はもう無いので、
// 画面サイズの上限（1 辺 8192px）での resend_req の最大（4 + タイル数 * 4）で読み捨てる
constexpr size_t kMaxDroppedPayload = 4 + (8192 / kTileSize) * (8192 / kTileSize) * 4;

// ping に載せる時刻。std::chrono::steady_clock（Windows では QPC）をマイクロ秒にしたもの
uint64_t NowMicros() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

// Winsock の初期化はプロセスに 1 回。デストラクタ順に依存しないよう静的に持つ
struct WinsockInit {
    WinsockInit() {
        WSADATA data{};
        ok = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }
    ~WinsockInit() {
        if (ok) {
            WSACleanup();
        }
    }
    bool ok = false;
};

bool EnsureWinsock() {
    static WinsockInit init;
    return init.ok;
}

enum class RecvResult {
    kOk,
    kClosed,   // 相手が正しく閉じた
    kTimeout,  // kIoTimeoutMs のあいだ 1 バイトも来なかった
    kError,
};

// 指定バイト数をきっちり受け取る。received にはその時点で受け取れていたバイト数を入れる
// （タイムアウトがパケットの途中かどうかの判定に使う）
RecvResult RecvExact(SOCKET socket, uint8_t* buffer, size_t len, size_t* received, int* wsaError) {
    *received = 0;
    *wsaError = 0;
    while (*received < len) {
        const int n = recv(socket, reinterpret_cast<char*>(buffer + *received),
                           static_cast<int>(std::min<size_t>(len - *received, 64 * 1024)), 0);
        if (n == 0) {
            return RecvResult::kClosed;
        }
        if (n < 0) {
            *wsaError = WSAGetLastError();
            if (*wsaError == WSAETIMEDOUT) {
                return RecvResult::kTimeout;
            }
            return RecvResult::kError;
        }
        *received += static_cast<size_t>(n);
    }
    return RecvResult::kOk;
}

// accept が返したエラーが、listen を続けたまま再試行できるものか
bool IsRetryableAcceptError(int wsaError) {
    switch (wsaError) {
        case WSAECONNRESET:   // 繋いだ直後に相手が切った
        case WSAECONNABORTED:
        case WSAEMFILE:  // ハンドルが一時的に足りない
        case WSAENOBUFS:
        case WSAEINTR:
        case WSAEWOULDBLOCK:
        case WSAETIMEDOUT:
        case WSAENETDOWN:
            return true;
        default:
            return false;
    }
}

}  // namespace

Server::~Server() {
    Stop();
    // デストラクタが呼ばれる時点で、このインスタンスを使う他スレッドはもういない
    // （呼び出し側の責任。ServerRunner::Stop() は所有スレッドの join 後に破棄する）。
    // ここで確実に閉じる
    Disconnect();
    CloseListenSocket();
}

bool Server::Start(uint16_t port, const std::string& bindAddress, const TileGrid& grid,
                   std::string* error) {
    if (!EnsureWinsock()) {
        *error = "WSAStartup failed";
        return false;
    }
    // screen 0 は接続をまたいでずっと残す。それ以外は接続中に AddChannel で足す
    {
        std::lock_guard<std::mutex> lock(channelsMutex_);
        if (channels_.count(0u) == 0) {
            channels_.emplace(0u, std::make_shared<ScreenChannel>(0u));
        }
        channels_.at(0)->SetGrid(grid);
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    if (inet_pton(AF_INET, bindAddress.c_str(), &address.sin_addr) != 1) {
        *error = "invalid bind address: " + bindAddress;
        return false;
    }

    const SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET) {
        *error = "socket failed: " + std::to_string(WSAGetLastError());
        return false;
    }

    // Windows の SO_REUSEADDR は listen 中のポートへの後乗りを許してしまうので使わない。
    // 代わりに排他指定で、他プロセスに同じポートを奪われないようにする
    BOOL exclusive = TRUE;
    setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
               reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));

    if (bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR) {
        *error = "bind failed: " + std::to_string(WSAGetLastError());
        closesocket(listener);
        return false;
    }
    if (listen(listener, 1) == SOCKET_ERROR) {
        *error = "listen failed: " + std::to_string(WSAGetLastError());
        closesocket(listener);
        return false;
    }

    listenSocket_ = static_cast<uintptr_t>(listener);
    return true;
}

void Server::Stop() {
    // GUI など別スレッドから呼ばれることがある。ソケットの実際のクローズは所有スレッド
    // （WaitForClient/Send を呼んでいるサーバースレッド）だけが行う。ここでは停止フラグを立て、
    // shutdown でブロック中の accept・send・recv を起こすだけにする（closesocket はしない。
    // 別スレッドが閉じるとハンドル再利用で別のソケットに誤送信するおそれがあるため）
    stopRequested_.store(true);
    {
        std::lock_guard<std::mutex> lock(disconnectMutex_);
        if (clientSocket_ != kInvalidSocket) {
            shutdown(static_cast<SOCKET>(clientSocket_), SD_BOTH);
        }
    }
    connected_.store(false);
}

void Server::CloseListenSocket() {
    // 所有スレッド（WaitForClient を呼んでいるスレッド）だけが呼ぶこと
    if (listenSocket_ != kInvalidSocket) {
        closesocket(static_cast<SOCKET>(listenSocket_));
        listenSocket_ = kInvalidSocket;
    }
}

AcceptResult Server::WaitForClient(std::string* error) {
    // 前のクライアントを畳み忘れたまま呼ぶと受信スレッドを二重に起動してしまう
    if (receiveThread_.joinable() || clientSocket_ != kInvalidSocket) {
        *error = "internal error: the previous client is still attached";
        return AcceptResult::kFatal;
    }

    const SOCKET listener = static_cast<SOCKET>(listenSocket_);
    sockaddr_in peer{};
    SOCKET client = INVALID_SOCKET;
    for (;;) {
        if (stopRequested_.load()) {
            *error = "stopped";
            return AcceptResult::kStopped;
        }
        // accept はブロックせず、select のタイムアウトでポーリングする。listen ソケットは
        // この所有スレッドだけが使うので、別スレッドの Stop() を取りこぼさずに済む
        fd_set readSet;
        FD_ZERO(&readSet);
        FD_SET(listener, &readSet);
        timeval pollTimeout{};
        pollTimeout.tv_sec = 0;
        pollTimeout.tv_usec = kAcceptPollMs * 1000;
        const int ready = select(0, &readSet, nullptr, nullptr, &pollTimeout);
        if (ready == SOCKET_ERROR) {
            const int wsaError = WSAGetLastError();
            *error = "select failed: " + std::to_string(wsaError);
            return IsRetryableAcceptError(wsaError) ? AcceptResult::kRetry : AcceptResult::kFatal;
        }
        if (ready == 0) {
            continue;  // タイムアウト。停止要求を見直して待ち直す
        }

        int peerLen = sizeof(peer);
        client = accept(listener, reinterpret_cast<sockaddr*>(&peer), &peerLen);
        if (client == INVALID_SOCKET) {
            const int wsaError = WSAGetLastError();
            *error = "accept failed: " + std::to_string(wsaError);
            return IsRetryableAcceptError(wsaError) ? AcceptResult::kRetry : AcceptResult::kFatal;
        }
        break;
    }

    // 差分は小さいパケットが続くので Nagle は切る
    BOOL noDelay = TRUE;
    setsockopt(client, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay),
               sizeof(noDelay));

    // 送受信とも 5 秒で諦める。送信が詰まったままフレームループが止まるのを防ぐ。
    // 受信側はパケットの途中でのタイムアウトだけを切断として扱う（下の ReceiveLoop）
    DWORD ioTimeout = kIoTimeoutMs;
    setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&ioTimeout),
               sizeof(ioTimeout));
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&ioTimeout),
               sizeof(ioTimeout));

    char addressText[INET_ADDRSTRLEN] = {};
    inet_ntop(AF_INET, &peer.sin_addr, addressText, sizeof(addressText));
    char connectedLine[96];
    std::snprintf(connectedLine, sizeof(connectedLine), "client connected: %s:%u", addressText,
                  ntohs(peer.sin_port));
    Log(connectedLine);

    {
        // 前の接続で足した画面を捨て、screen 0 だけに戻す。前の接続の画面の送信スレッドは
        // 所有スレッドが畳んでから WaitForClient を呼ぶので、もう誰も使っていない
        std::lock_guard<std::mutex> lock(channelsMutex_);
        for (auto it = channels_.begin(); it != channels_.end();) {
            if (it->first != 0u) {
                it = channels_.erase(it);
            } else {
                it->second->ResetForConnection();
                ++it;
            }
        }
        screenIds_.Reset();
    }
    {
        std::lock_guard<std::mutex> lock(multiScreenMutex_);
        multiScreenCapsReceived_ = false;
        multiScreenCapsTaken_ = false;
        multiScreenCapsFlags_ = 0;
    }
    {
        std::lock_guard<std::mutex> lock(rttMutex_);
        rtt_ = RttStats();
        pings_ = PingHistory();
    }
    clientSocket_ = static_cast<uintptr_t>(client);
    connected_.store(true);
    receiveThread_ = std::thread([this] { ReceiveLoop(); });
    return AcceptResult::kConnected;
}

ScreenChannel* Server::Channel(uint32_t screenId) {
    std::lock_guard<std::mutex> lock(channelsMutex_);
    const auto it = channels_.find(screenId);
    return it == channels_.end() ? nullptr : it->second.get();
}

ScreenChannel* Server::AddChannel(uint32_t screenId, std::function<void()> wake) {
    auto channel = std::make_shared<ScreenChannel>(screenId);
    // 受信スレッドから見えるようになる前に設定する
    channel->SetWakeNotifier(std::move(wake));
    std::lock_guard<std::mutex> lock(channelsMutex_);
    if (!screenIds_.Add(screenId)) {
        return nullptr;
    }
    ScreenChannel* const result = channel.get();
    channels_[screenId] = std::move(channel);
    return result;
}

bool Server::TakeMultiScreenCaps(uint32_t* flags) {
    std::lock_guard<std::mutex> lock(multiScreenMutex_);
    if (!multiScreenCapsReceived_ || multiScreenCapsTaken_) {
        return false;
    }
    multiScreenCapsTaken_ = true;
    *flags = multiScreenCapsFlags_;
    return true;
}

bool Server::Send(const std::vector<uint8_t>& packet) {
    // 画面ごとのスレッドが同じソケットに書くので、1 パケットを書き終えるまで排他する
    // （途中で他のパケットが割り込むとストリームが壊れる）
    std::lock_guard<std::mutex> sendLock(sendMutex_);
    if (!connected_.load()) {
        return false;
    }
    const SOCKET socket = static_cast<SOCKET>(clientSocket_);
    size_t sent = 0;
    while (sent < packet.size()) {
        const int n = send(socket, reinterpret_cast<const char*>(packet.data() + sent),
                           static_cast<int>(std::min<size_t>(packet.size() - sent, 64 * 1024)), 0);
        if (n <= 0) {
            const int wsaError = WSAGetLastError();
            // タイムアウトした場合、何バイト出ていったかは分からない。
            // 途中まで送ったストリームは使えないので、いずれにせよ切る
            char reason[96];
            std::snprintf(reason, sizeof(reason), "%s (WSA %d)",
                          wsaError == WSAETIMEDOUT ? "send timed out" : "send failed", wsaError);
            FailConnection(reason);
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    bytesSent_.fetch_add(packet.size());
    return true;
}

bool Server::SendTileBatches(ScreenChannel& channel,
                             const std::vector<std::vector<uint8_t>>& packets,
                             uint16_t frameSeq) {
    if (packets.empty()) {
        return true;
    }
    std::vector<size_t> packetBytes;
    packetBytes.reserve(packets.size());
    for (const std::vector<uint8_t>& packet : packets) {
        packetBytes.push_back(packet.size());
    }
    // 送る前に記録する。送った直後に届いた batch_ack を「記録が空」と取り違えない
    channel.AddUnackedFrame(frameSeq, packetBytes);
    for (const std::vector<uint8_t>& packet : packets) {
        if (!Send(packet)) {
            return false;
        }
    }
    return true;
}

void ScreenChannel::AddUnackedFrame(uint16_t frameSeq, const std::vector<size_t>& packetBytes) {
    std::lock_guard<std::mutex> lock(ackMutex_);
    acks_.AddFrame(frameSeq, packetBytes);
    flow_.maxUnackedFrames = std::max<size_t>(flow_.maxUnackedFrames, acks_.UnackedFrames());
    flow_.maxUnackedBytes = std::max<size_t>(flow_.maxUnackedBytes, acks_.UnackedBytes());
}

size_t ScreenChannel::UnackedFrames() {
    std::lock_guard<std::mutex> lock(ackMutex_);
    return acks_.UnackedFrames();
}

void ScreenChannel::TakeFlowStats(FlowStats* stats) {
    std::lock_guard<std::mutex> lock(ackMutex_);
    *stats = flow_;
    // 送らなかった区間でも、残っている未確認ぶんは最大に含める
    flow_.maxUnackedFrames = acks_.UnackedFrames();
    flow_.maxUnackedBytes = acks_.UnackedBytes();
}

bool ScreenChannel::RecordBatchAck(uint16_t frameSeq, char* reason, size_t reasonSize) {
    bool failed = false;
    bool unblocked = false;
    {
        std::lock_guard<std::mutex> lock(ackMutex_);
        const size_t framesBefore = acks_.UnackedFrames();
        if (acks_.UnackedPackets() == 0) {
            std::snprintf(reason, reasonSize,
                          "batch_ack (frame_seq %u) without a pending tile_batch",
                          static_cast<unsigned>(frameSeq));
            failed = true;
        } else if (!acks_.Ack(frameSeq)) {
            std::snprintf(reason, reasonSize,
                          "batch_ack frame_seq %u does not match the oldest tile_batch",
                          static_cast<unsigned>(frameSeq));
            failed = true;
        } else {
            unblocked = framesBefore >= kMaxUnackedFrames &&
                        acks_.UnackedFrames() < kMaxUnackedFrames;
        }
    }
    if (failed) {
        return false;
    }
    ackedPackets_.fetch_add(1);
    // 未確認が上限以上から上限未満に戻った瞬間だけ、送りを見送って眠っている送信スレッドを
    // 起こす。それ以外の ack では送れるかどうかが変わらないので起こさない
    if (unblocked) {
        Wake();
    }
    return true;
}

void ScreenChannel::ResetForConnection() {
    {
        std::lock_guard<std::mutex> lock(resendMutex_);
        resendTiles_.clear();
        resendAll_ = false;
    }
    {
        std::lock_guard<std::mutex> lock(ackMutex_);
        acks_.Clear();
        flow_ = FlowStats();
    }
    ackedPackets_.store(0);
    {
        std::lock_guard<std::mutex> lock(videoMutex_);
        clientCapsHevc_ = false;
        clientCapsChanged_ = false;
        keyframeRequested_ = false;
    }
}

bool Server::SendPing(uint16_t frameSeq) {
    const uint64_t now = NowMicros();
    {
        std::lock_guard<std::mutex> lock(rttMutex_);
        pings_.Add(now);
    }
    return Send(BuildPing(now, frameSeq));
}

void Server::TakeRttStats(RttStats* stats) {
    std::lock_guard<std::mutex> lock(rttMutex_);
    *stats = rtt_;
    rtt_ = RttStats();
}

void Server::RecordPong(uint64_t serverTimeUs) {
    const uint64_t now = NowMicros();
    std::lock_guard<std::mutex> lock(rttMutex_);
    // 送っていない時刻や 2 度目の pong は統計を歪めるだけなので数えない。
    // 計測用の値なので、それで接続は切らない
    uint64_t rttUs = 0;
    if (!pings_.Match(serverTimeUs, now, &rttUs)) {
        return;
    }
    const double ms = static_cast<double>(rttUs) / 1000.0;
    ++rtt_.count;
    rtt_.totalMs += ms;
    rtt_.maxMs = std::max<double>(rtt_.maxMs, ms);
}

void ScreenChannel::SetGrid(const TileGrid& grid) {
    {
        std::lock_guard<std::mutex> lock(gridMutex_);
        grid_ = grid;
        gridGeneration_.fetch_add(1);
    }
    // 世代を進めてから消す。受信スレッドが世代の照合を済ませて積んだものは、ここで消える。
    // 照合がこの後なら世代が合わずに捨てられる
    std::lock_guard<std::mutex> lock(resendMutex_);
    resendTiles_.clear();
    resendAll_ = false;
}

void ScreenChannel::SnapshotGrid(TileGrid* grid, uint64_t* generation) {
    std::lock_guard<std::mutex> lock(gridMutex_);
    *grid = grid_;
    *generation = gridGeneration_.load();
}

void ScreenChannel::TakeResendRequests(std::vector<TileIndex>* tiles, bool* allTiles) {
    std::lock_guard<std::mutex> lock(resendMutex_);
    tiles->swap(resendTiles_);
    resendTiles_.clear();
    *allTiles = resendAll_;
    resendAll_ = false;
}

void ScreenChannel::RecordResendRequest(const std::vector<TileIndex>& tiles, const TileGrid& grid,
                                        uint64_t gridGeneration) {
    {
        std::lock_guard<std::mutex> lock(resendMutex_);
        if (gridGeneration != gridGeneration_.load()) {
            // 解釈している間に SetGrid された。古い grid の座標なので積まない
            // （サイズ変更後は全タイルを送り直すので、要求を捨てても取りこぼさない）
            return;
        }
        if (tiles.empty()) {
            // count=0 は全画面の再送要求
            resendAll_ = true;
            resendTiles_.clear();
        } else if (!resendAll_) {
            resendTiles_.insert(resendTiles_.end(), tiles.begin(), tiles.end());
            // 悪意のある繰り返しで無限に伸びないよう、タイル総数ぶんで頭打ちにする
            if (resendTiles_.size() > static_cast<size_t>(grid.TileCount())) {
                resendAll_ = true;
                resendTiles_.clear();
            }
        }
    }
    // キャプチャはフレームが届くまで送信スレッドが眠っている。次のフレームを待たずに応える
    Wake();
}

bool ScreenChannel::TakeClientCapsChange(bool* hevcCapable) {
    std::lock_guard<std::mutex> lock(videoMutex_);
    if (!clientCapsChanged_) {
        return false;
    }
    clientCapsChanged_ = false;
    *hevcCapable = clientCapsHevc_;
    return true;
}

bool ScreenChannel::TakeKeyframeRequested() {
    std::lock_guard<std::mutex> lock(videoMutex_);
    if (!keyframeRequested_) {
        return false;
    }
    keyframeRequested_ = false;
    return true;
}

void ScreenChannel::RecordClientCaps(uint32_t flags) {
    {
        std::lock_guard<std::mutex> lock(videoMutex_);
        clientCapsHevc_ = (flags & kClientCapHevc) != 0;
        clientCapsChanged_ = true;
    }
    Wake();
}

void ScreenChannel::RecordKeyframeReq() {
    {
        std::lock_guard<std::mutex> lock(videoMutex_);
        keyframeRequested_ = true;
    }
    Wake();
}

void ScreenChannel::Wake() {
    if (wakeNotify_) {
        wakeNotify_();
    }
}

void Server::Disconnect() {
    // 所有スレッド（ThreadMain）だけが呼ぶ。二重に呼ばれても、先に片付けたほうが
    // clientSocket_ を戻すので後勝ちは no-op になる（デストラクタからの呼び出しにも備える）
    std::lock_guard<std::mutex> lock(disconnectMutex_);
    if (clientSocket_ == kInvalidSocket) {
        return;
    }
    connected_.store(false);
    // 受信スレッドの recv を起こしてから join する
    shutdown(static_cast<SOCKET>(clientSocket_), SD_BOTH);
    if (receiveThread_.joinable()) {
        receiveThread_.join();
    }
    // closesocket はスレッドを畳んだ後にだけ呼ぶ（ハンドル再利用の取り違えを避ける）
    closesocket(static_cast<SOCKET>(clientSocket_));
    clientSocket_ = kInvalidSocket;
}

void Server::FailConnection(const char* reason) {
    if (connected_.exchange(false)) {
        char line[128];
        std::snprintf(line, sizeof(line), "disconnecting client: %s", reason);
        Log(line);
        shutdown(static_cast<SOCKET>(clientSocket_), SD_BOTH);
        // フレーム待ちで眠っている画面ごとの送信スレッドに切断を気づかせる
        std::lock_guard<std::mutex> lock(channelsMutex_);
        for (auto& entry : channels_) {
            entry.second->Wake();
        }
    }
}

void Server::Log(const std::string& line) {
    if (logCallback_) {
        logCallback_(line + "\n");
    } else {
        std::printf("%s\n", line.c_str());
        std::fflush(stdout);
    }
}

void Server::ReceiveLoop() {
    const SOCKET socket = static_cast<SOCKET>(clientSocket_);
    std::vector<uint8_t> payload;

    char reason[96];
    while (connected_.load()) {
        uint8_t headerBytes[kHeaderSize] = {};
        size_t received = 0;
        int wsaError = 0;
        const RecvResult result = RecvExact(socket, headerBytes, kHeaderSize, &received, &wsaError);
        if (result == RecvResult::kTimeout) {
            if (received == 0) {
                // クライアントは resend_req が要るときと pong・batch_ack しか送ってこない。
                // パケットの切れ目で黙っているのは正常なので待ち直す
                continue;
            }
            FailConnection("receive timed out in the middle of a header");
            return;
        }
        if (result == RecvResult::kClosed) {
            FailConnection("client closed the connection");
            return;
        }
        if (result == RecvResult::kError) {
            std::snprintf(reason, sizeof(reason), "receive failed (WSA %d)", wsaError);
            FailConnection(reason);
            return;
        }

        PacketHeader header;
        if (!ParseHeader(headerBytes, kHeaderSize, &header)) {
            // magic 不一致か payload_len > 32MiB
            FailConnection("malformed packet header");
            return;
        }
        if (header.type != kTypeResendReq && header.type != kTypePong &&
            header.type != kTypeBatchAck && header.type != kTypeClientCaps &&
            header.type != kTypeKeyframeReq) {
            FailConnection("unexpected packet type from client");
            return;
        }
        // resend_req・pong・batch_ack・client_caps・keyframe_req は非圧縮（docs/protocol.md）
        if (header.codec != kCodecRaw) {
            FailConnection("unexpected codec from client");
            return;
        }
        // 画面ごとのパケットの宛先（docs/protocol.md「複数画面」）。一度も一覧に載せていない
        // screen_id は不正として切る。削除済みの screen_id 宛ては読み捨てる（切断しない）。
        // 使っている間に画面が消えても困らないよう shared_ptr を写しておく
        std::shared_ptr<ScreenChannel> channel;
        ScreenRoute route = ScreenRoute::kReject;
        {
            std::lock_guard<std::mutex> lock(channelsMutex_);
            route = screenIds_.Route(header.screenId);
            const auto it = channels_.find(header.screenId);
            if (route == ScreenRoute::kDeliver && it != channels_.end()) {
                channel = it->second;
            } else if (route == ScreenRoute::kDeliver) {
                route = ScreenRoute::kReject;  // 一覧にあるのに状態が無い（起きないはず）
            }
        }
        if (route == ScreenRoute::kReject) {
            FailConnection("unexpected screen_id from client");
            return;
        }
        // pong の payload_len は 8 ちょうど。本体を読む前に弾く
        if (header.type == kTypePong && header.payloadLen != kPingPayloadLen) {
            FailConnection("malformed pong");
            return;
        }
        // batch_ack の payload_len は 4 ちょうど
        if (header.type == kTypeBatchAck && header.payloadLen != kBatchAckPayloadLen) {
            FailConnection("malformed batch_ack");
            return;
        }
        // client_caps の payload_len は 4 ちょうど
        if (header.type == kTypeClientCaps && header.payloadLen != kClientCapsPayloadLen) {
            FailConnection("malformed client_caps");
            return;
        }
        // keyframe_req の payload_len は 0
        if (header.type == kTypeKeyframeReq && header.payloadLen != 0) {
            FailConnection("malformed keyframe_req");
            return;
        }
        // 画面サイズは接続中にも変わりうる（キャプチャ対象の解像度変更）。パケットごとに読み直す。
        // Quest が古い config のタイル座標で出した resend_req が、変更後に届いて新しい grid で
        // 範囲外になった場合は、ParseResendReq が失敗して切断になる（再接続で config からやり直す）
        TileGrid grid;
        uint64_t gridGeneration = 0;
        if (channel != nullptr) {
            channel->SnapshotGrid(&grid, &gridGeneration);
        }
        // resend_req・pong・batch_ack・client_caps・keyframe_req 以外は受け付けないので、
        // 払い出すバッファはこの上限で足りる。payload_len が 32MiB 以下でも、ここを超えていれば
        // 不正として切る
        const size_t maxPayload = channel != nullptr
                                      ? 4 + static_cast<size_t>(grid.TileCount()) * 4
                                      : kMaxDroppedPayload;
        if (header.payloadLen > maxPayload) {
            FailConnection("payload too large");
            return;
        }

        payload.resize(header.payloadLen);
        if (header.payloadLen > 0) {
            const RecvResult body =
                RecvExact(socket, payload.data(), payload.size(), &received, &wsaError);
            if (body == RecvResult::kTimeout) {
                // ヘッダだけ送って黙るのは正常な動作ではない
                FailConnection("receive timed out in the middle of a payload");
                return;
            }
            if (body == RecvResult::kClosed) {
                FailConnection("client closed the connection");
                return;
            }
            if (body == RecvResult::kError) {
                std::snprintf(reason, sizeof(reason), "receive failed (WSA %d)", wsaError);
                FailConnection(reason);
                return;
            }
        }

        if (channel == nullptr) {
            // 削除済みの画面宛て。payload は読み終えたので捨てる（docs/protocol.md「複数画面」）
            continue;
        }

        if (header.type == kTypePong) {
            uint64_t serverTimeUs = 0;
            if (!ParsePong(payload.data(), payload.size(), &serverTimeUs)) {
                FailConnection("malformed pong");
                return;
            }
            RecordPong(serverTimeUs);
            continue;
        }
        if (header.type == kTypeBatchAck) {
            uint16_t ackedSeq = 0;
            if (!ParseBatchAck(payload.data(), payload.size(), &ackedSeq)) {
                FailConnection("malformed batch_ack");
                return;
            }
            if (!channel->RecordBatchAck(ackedSeq, reason, sizeof(reason))) {
                // TCP なので順序は崩れない。食い違うのは相手の実装が仕様どおりでないとき
                FailConnection(reason);
                return;
            }
            continue;
        }
        if (header.type == kTypeClientCaps) {
            uint32_t flags = 0;
            if (!ParseClientCaps(payload.data(), payload.size(), &flags)) {
                FailConnection("malformed client_caps");
                return;
            }
            // bit0（HEVC）はヘッダの screen_id の画面ごと。bit1（複数画面）と最大画面数は接続全体で、
            // screen 0 に届いたものだけを見る
            channel->RecordClientCaps(flags);
            if (header.screenId == 0 && (flags & kClientCapMultiScreen) != 0) {
                bool first = false;
                {
                    std::lock_guard<std::mutex> lock(multiScreenMutex_);
                    if (!multiScreenCapsReceived_) {
                        multiScreenCapsReceived_ = true;
                        multiScreenCapsFlags_ = flags;
                        first = true;
                    }
                }
                if (first && multiScreenNotify_) {
                    multiScreenNotify_();
                }
            }
            continue;
        }
        if (header.type == kTypeKeyframeReq) {
            if (!ParseKeyframeReq(payload.data(), payload.size())) {
                FailConnection("malformed keyframe_req");
                return;
            }
            channel->RecordKeyframeReq();
            continue;
        }

        std::vector<TileIndex> tiles;
        if (!ParseResendReq(payload.data(), payload.size(), static_cast<uint16_t>(grid.tilesX),
                            static_cast<uint16_t>(grid.tilesY), &tiles)) {
            FailConnection("malformed resend_req");
            return;
        }

        channel->RecordResendRequest(tiles, grid, gridGeneration);
    }
}

}  // namespace qvdp
