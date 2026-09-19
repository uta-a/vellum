#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>

#include "discovery.h"

// LAN 探索（docs/protocol.md「LAN 探索」）の問い合わせに答える UDP の待ち受け（Winsock）。
// ServerRunner が、bind アドレスがループバック以外のときだけ起動する。
// ソケットは受信スレッドが所有し、閉じるのもそのスレッドだけ（Server と同じく、別スレッドからは
// 停止フラグを立てるだけ。受信は select のタイムアウトでポーリングして停止要求を拾う）

namespace qvdp {

struct DiscoveryResponderOptions {
    std::string bindAddress;           // IPv4。TCP の待ち受けと同じアドレス
    uint16_t udpPort = kDiscoveryPort; // 0 なら空いているポート（テスト用）
    uint16_t tcpPort = 0;              // 返事に載せる QVDP の TCP ポート
    std::string serverName;            // 返事に載せる名前（kMaxDiscoveryNameBytes に切り詰める）
    // ループバックの送り元にも答える（同じ PC 内で往復を確かめるテスト用。既定は false で、
    // プライベート範囲の送り元にだけ答える）
    bool allowLoopbackPeers = false;
};

class DiscoveryResponder {
public:
    using LogCallback = std::function<void(const std::string& line)>;

    DiscoveryResponder() = default;
    ~DiscoveryResponder();
    DiscoveryResponder(const DiscoveryResponder&) = delete;
    DiscoveryResponder& operator=(const DiscoveryResponder&) = delete;

    // 受信スレッドが諦めたときの理由の行（末尾に改行を含む）を受け取る。Start() より前に設定する
    void SetErrorCallback(LogCallback callback) { errorCallback_ = std::move(callback); }

    // UDP ソケットを bind して受信スレッドを起動する。bind できなければ false
    bool Start(const DiscoveryResponderOptions& options, std::string* error);

    // 実際に bind したポート（udpPort=0 のときの確認用）
    uint16_t BoundPort() const { return boundPort_; }

    // 停止を要求する（どのスレッドから呼んでもよい。ソケットは閉じない）
    void RequestStop() { stopRequested_.store(true); }

    // 停止を要求し、受信スレッドの終了（ソケットのクローズ）を待つ。受信スレッドからは呼ばない
    void Stop();

private:
    void ThreadMain();

    DiscoveryResponderOptions options_;
    LogCallback errorCallback_;
    uintptr_t socket_ = ~static_cast<uintptr_t>(0);  // INVALID_SOCKET。受信スレッドが閉じる
    uint16_t boundPort_ = 0;
    bool winsockStarted_ = false;
    std::atomic<bool> stopRequested_{false};
    std::thread thread_;
};

// このマシンのコンピューター名（DNS ホスト名）を UTF-8 で返す。取れなければ空
std::string LocalComputerName();

}  // namespace qvdp
