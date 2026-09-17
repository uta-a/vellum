#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "protocol.h"
#include "tiles.h"

// QVDP の TCP サーバー。フェーズ2 では同時に 1 クライアントだけ扱う。
// 送信は呼び出し側（メインスレッド）、受信は専用スレッドで、受信側は resend_req しか解釈しない。

namespace qvdp {

// accept の結果。一過性のエラーでプロセスを終わらせないよう、致命的かどうかを分ける
enum class AcceptResult {
    kConnected,
    kRetry,  // 相手が繋ぐ前に切った、一時的に資源が足りない等。listen は生きている
    kFatal,  // listen ソケット自体が使えない
};

class Server {
public:
    ~Server();

    // listen を開始する。bindAddress は "0.0.0.0" のような IPv4 アドレス
    bool Start(uint16_t port, const std::string& bindAddress, const TileGrid& grid,
               std::string* error);
    void Stop();

    // クライアントが来るまでブロックする。既に 1 つ繋がっている間は呼ばない
    AcceptResult WaitForClient(std::string* error);

    bool Connected() const { return connected_.load(); }

    // パケットを 1 つ送る。落ちたら false（呼び出し側は Disconnect して accept に戻る）
    bool Send(const std::vector<uint8_t>& packet);

    // 受信スレッドが溜めた再送要求を取り出す。count=0 の全画面要求は *allTiles=true
    void TakeResendRequests(std::vector<TileIndex>* tiles, bool* allTiles);

    // 受信スレッドを畳んでソケットを閉じる
    void Disconnect();

    uint64_t BytesSent() const { return bytesSent_.load(); }

private:
    void ReceiveLoop();
    // 相手が閉じるか不正なパケットを送ってきたときに呼ぶ。理由をログに出す
    void FailConnection(const char* reason);

    TileGrid grid_;
    uintptr_t listenSocket_ = ~static_cast<uintptr_t>(0);  // INVALID_SOCKET
    uintptr_t clientSocket_ = ~static_cast<uintptr_t>(0);
    std::atomic<bool> connected_{false};
    std::atomic<uint64_t> bytesSent_{0};
    std::thread receiveThread_;

    std::mutex resendMutex_;
    std::vector<TileIndex> resendTiles_;
    bool resendAll_ = false;
};

}  // namespace qvdp
