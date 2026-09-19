#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "protocol.h"
#include "tiles.h"

// QVDP の TCP サーバー。フェーズ2 では同時に 1 クライアントだけ扱う。
// 送信は呼び出し側（メインスレッド）、受信は専用スレッドで、受信側は resend_req・pong・batch_ack
// しか解釈しない。

namespace qvdp {

// 流量制御（batch_ack）の統計。前回 TakeFlowStats を呼んでからの最大
struct FlowStats {
    size_t maxUnackedFrames = 0;
    size_t maxUnackedBytes = 0;
};

// accept の結果。一過性のエラーでプロセスを終わらせないよう、致命的かどうかを分ける
enum class AcceptResult {
    kConnected,
    kRetry,  // 相手が繋ぐ前に切った、一時的に資源が足りない等。listen は生きている
    kStopped,  // Stop() が要求された。listen ソケットはまだ開いている（呼び出し側が閉じる）
    kFatal,  // listen ソケット自体が使えない
};

// pong から求めた往復時間。前回 TakeRttStats を呼んでからの累計
struct RttStats {
    size_t count = 0;
    double totalMs = 0.0;
    double maxMs = 0.0;
};

class Server {
public:
    using LogCallback = std::function<void(const std::string&)>;

    ~Server();

    // "client connected: ..."・"disconnecting client: ..." の行を受け取るコールバック（省略可）。
    // 設定しなければ従来どおり stdout に printf する（CLI の出力を変えないための既定動作）
    void SetLogCallback(LogCallback callback) { logCallback_ = std::move(callback); }

    // listen を開始する。bindAddress は "127.0.0.1" のような IPv4 アドレス
    bool Start(uint16_t port, const std::string& bindAddress, const TileGrid& grid,
               std::string* error);

    // 停止を要求する。GUI など、WaitForClient/Send を呼んでいるスレッド（所有スレッド）とは
    // 別のスレッドから呼んでもよい。停止フラグを立て、繋がっていれば shutdown で送受信を
    // 起こすだけで、ソケットは閉じない（closesocket を別スレッドから呼ぶとハンドル再利用で
    // 誤送信するおそれがあるため）。実際に閉じるのは所有スレッドが WaitForClient の戻り値を
    // 見てから Disconnect()・CloseListenSocket() を呼ぶ番（server_runner.cpp の ThreadMain）
    void Stop();

    // クライアントが来るまで待つ。ブロックはせず、内部で kAcceptPollMs ごとに停止要求を
    // 確認する（select のタイムアウト）ので、Stop() を取りこぼさない。既に 1 つ繋がっている
    // 間は呼ばない
    AcceptResult WaitForClient(std::string* error);

    // listen ソケットを閉じる。所有スレッド（WaitForClient を呼んでいるスレッド）だけが呼ぶこと。
    // Stop() 後、accept ループを抜けたときに呼ぶ（server_runner.cpp の ThreadMain）
    void CloseListenSocket();

    bool Connected() const { return connected_.load(); }

    // パケットを 1 つ送る。落ちたら false（呼び出し側は Disconnect して accept に戻る）
    bool Send(const std::vector<uint8_t>& packet);

    // 1 フレームぶんの tile_batch（packets）を送る。送る前に未確認として記録し、
    // 受信スレッドが batch_ack を受けるたびに先頭から取り除く。落ちたら false
    bool SendTileBatches(const std::vector<std::vector<uint8_t>>& packets, uint16_t frameSeq);

    // 未確認の tile_batch が残っているフレームの数。
    // kMaxUnackedFrames 以上なら新しいフレームは送らない
    size_t UnackedFrames();

    // この接続で受けた batch_ack の数（ack が進んでいるかを見る）
    uint64_t AckedPackets() const { return ackedPackets_.load(); }

    // 未確認の tile_batch の最大を取り出し、今の値から数え直す
    void TakeFlowStats(FlowStats* stats);

    // 画面サイズが変わったときに呼ぶ（config を送り直す前）。以降の resend_req は新しい
    // タイル数で検証する。溜まっている再送要求と、古い grid で解釈中の再送要求は捨てる
    void SetGrid(const TileGrid& grid);

    // 再送要求を積んだとき・batch_ack で未確認が kMaxUnackedFrames 未満に戻ったとき・
    // 接続を切ったときに呼ぶ関数（フレーム待ちのメインスレッドを起こす）。
    // 受信スレッドからもメインスレッドからも呼ばれる。WaitForClient より前に 1 回だけ設定する
    void SetWakeNotifier(std::function<void()> notify) { wakeNotify_ = std::move(notify); }

    // 受信スレッドが溜めた再送要求を取り出す。count=0 の全画面要求は *allTiles=true
    void TakeResendRequests(std::vector<TileIndex>* tiles, bool* allTiles);

    // client_caps（type=8）が届いていれば、前回取り出してからの最新の値（bit0）を
    // hevcCapable に入れて true。届いていなければ false（何も変えない）
    bool TakeClientCapsChange(bool* hevcCapable);

    // keyframe_req（type=9）を受けていれば true にして内部フラグを下ろす
    // （次のエンコードまでに届いた分は 1 回にまとめる）
    bool TakeKeyframeRequested();

    // type=5 ping を送る。payload はこのサーバーの単調増加クロック（マイクロ秒）
    bool SendPing(uint16_t frameSeq);

    // pong から求めた往復時間を取り出して累計を 0 に戻す
    void TakeRttStats(RttStats* stats);

    // 受信スレッドを畳んでクライアントソケットを閉じる。所有スレッド（ThreadMain）だけが呼ぶこと
    // （Stop() は別スレッドから呼べるが、shutdown だけでここは呼ばない）
    void Disconnect();

    uint64_t BytesSent() const { return bytesSent_.load(); }

private:
    void ReceiveLoop();
    // pong の時刻から往復時間を出して積む（受信スレッド）
    void RecordPong(uint64_t serverTimeUs);
    // batch_ack を送った順の記録と照合する（受信スレッド）。仕様違反なら切断して false
    bool RecordBatchAck(uint16_t frameSeq);
    // client_caps を受けたときに呼ぶ（受信スレッド）
    void RecordClientCaps(uint32_t flags);
    // keyframe_req を受けたときに呼ぶ（受信スレッド）
    void RecordKeyframeReq();
    // 相手が閉じるか不正なパケットを送ってきたときに呼ぶ。理由をログに出す
    void FailConnection(const char* reason);
    // "line\n" を logCallback_ があればそれへ、なければ stdout へ出す
    void Log(const std::string& line);

    LogCallback logCallback_;
    // Disconnect() を複数回呼んでも安全にするための排他（所有スレッドからの二重呼び出しや
    // デストラクタからの呼び出しに備える。後勝ちは no-op になる）。Stop() が clientSocket_ に
    // shutdown するときの排他にも使う
    std::mutex disconnectMutex_;
    // GUI など別スレッドから Stop() が呼ばれたか。WaitForClient の accept ポーリングが見る
    std::atomic<bool> stopRequested_{false};

    std::mutex gridMutex_;  // grid_ は受信スレッドも読む
    TileGrid grid_;
    // SetGrid のたびに増える。受信スレッドは解釈に使った grid の世代を覚えておき、
    // 再送要求を積む直前（resendMutex_ の中）に照合して、古い grid のものは捨てる
    std::atomic<uint64_t> gridGeneration_{0};
    uintptr_t listenSocket_ = ~static_cast<uintptr_t>(0);  // INVALID_SOCKET
    uintptr_t clientSocket_ = ~static_cast<uintptr_t>(0);
    std::atomic<bool> connected_{false};
    std::atomic<uint64_t> bytesSent_{0};
    std::thread receiveThread_;

    std::mutex resendMutex_;
    std::vector<TileIndex> resendTiles_;
    bool resendAll_ = false;
    std::function<void()> wakeNotify_;

    std::mutex rttMutex_;
    RttStats rtt_;
    PingHistory pings_;  // 送った ping の時刻。一致した pong だけを往復時間に数える

    std::mutex ackMutex_;
    BatchAckTracker acks_;  // 送った tile_batch。batch_ack で先頭から取り除く
    FlowStats flow_;
    std::atomic<uint64_t> ackedPackets_{0};

    // HEVC 動画モード（docs/protocol.md）。client_caps・keyframe_req は受信スレッドが書き、
    // メインスレッドが Take* で取り出す
    std::mutex videoMutex_;
    bool clientCapsHevc_ = false;
    bool clientCapsChanged_ = false;
    bool keyframeRequested_ = false;
};

}  // namespace qvdp
