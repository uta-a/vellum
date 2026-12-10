#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "frame_source.h"
#include "server.h"

// vellum-server（CLI）と vellum（GUI）で共有するサーバー本体。main.cpp のクライアント待ち受け
// 〜RunSession だったものをライブラリ化し、別スレッドで起動・停止できるようにしたもの。
// CLI（pc/src/main.cpp）は引数を ServerConfig に詰めて Start()/Join() を呼ぶだけの薄いラッパーになる。
// GUI（pc/gui）は Start()/Stop() で開始・停止し、GetStats()/ログコールバックで状態を表示する。

namespace qvdp {

class DiscoveryResponder;
class SessionScreen;

// --width/--height（合成パターン・連番 PNG）の既定値と上限。ParseArgs のバリデーションと
// PrintUsage の表示にも使うので公開しておく
constexpr int kDefaultWidth = 1280;
constexpr int kDefaultHeight = 800;
constexpr uint16_t kDefaultPort = 9631;
constexpr double kDefaultFps = 10.0;
// キャプチャで --fps を指定しなかったときの上限
constexpr double kDefaultCaptureMaxFps = 120.0;
constexpr double kMaxFps = 240.0;
constexpr int kMaxScreenSize = 16384;
// --video hevc の既定ビットレートと --video-bitrate の範囲
constexpr int kDefaultVideoBitrateMbps = 50;
constexpr int kMinVideoBitrateMbps = 1;
constexpr int kMaxVideoBitrateMbps = 500;

enum class VideoMode { kOff, kHevc };

// RunSession 相当のループを回すのに必要な設定。main.cpp の Options に対応する
struct ServerConfig {
    // 空でなければそのモニタたちをキャプチャする（ListMonitors の index）。書いた順に screen_id
    // 0, 1, 2 を割り当てる（先頭が screen 0）。最大 kMaxScreens 個、重複なし
    std::vector<int> captureMonitors;
    bool captureCursor = true;
    bool dirtyRegions = false;
    std::string dir;  // 空なら合成パターン
    SyntheticScenario scenario = SyntheticScenario::kTyping;
    int width = kDefaultWidth;
    int height = kDefaultHeight;
    double fps = kDefaultFps;
    bool fpsSpecified = false;
    uint16_t port = kDefaultPort;
    // 既定はループバック。LAN に出すときは呼び出し側が明示すること
    std::string bindAddress = "127.0.0.1";
    VideoMode video = VideoMode::kHevc;
    int videoBitrateMbps = kDefaultVideoBitrateMbps;
    // システム音声（48kHz ステレオ PCM）を type=11 audio_frame で送る（フェーズ 10）
    bool audio = false;
};

// GetStats() で取れる、今の接続の状態のスナップショット（[stat]/[lat] 相当）。
// 1 秒ごとの集計が終わるたびに更新される。接続前・切断直後は connected=false のまま、
// mode 等は直前の値が残らないよう空/既定値に戻る
struct ServerRunnerStats {
    bool running = false;       // Start 後、Stop するか致命的なエラーで止まるまで true
    bool connected = false;     // クライアントが接続中
    bool sourceFailed = false;  // 画面の出どころが復旧不能で止まった（running は false になる）
    std::string mode;           // "lossless" | "video"（接続中のみ）
    double sentFps = 0.0;
    double sentKiBps = 0.0;
    double rttMs = -1.0;          // 負値は未計測（クライアントが pong に応えていない）
    double totalLatencyMs = -1.0; // [lat] total（負値は未計測）
    double encodeLatencyMs = -1.0;// [lat] enc（負値は未計測）
    bool idle = false;
};

// 1 クライアントぶんの画面のセッション（SessionScreen、session_screen.h）の終わり方
// （ServerRunner の内部用だが、テストしやすいようヘッダにも出しておく）
enum class SessionEnd {
    kDisconnected,  // 次のクライアントを待つ
    kSourceFailed,  // 画面の出どころが復旧不能。サーバーを終える
};

class ServerRunner {
public:
    using LogCallback = std::function<void(const std::string& line)>;

    ServerRunner();
    ~ServerRunner();
    ServerRunner(const ServerRunner&) = delete;
    ServerRunner& operator=(const ServerRunner&) = delete;

    // ログ行（末尾に改行を含む）を受け取るコールバック。Start() より前に設定すること。
    // 設定しなければログはどこにも出ない（CLI は stdout に出すコールバックを渡す）
    void SetLogCallback(LogCallback callback);

    // 一時的な accept の失敗・致命的な listen エラーなど、元の CLI では stderr に出していた行を
    // 受け取るコールバック（省略可）。CLI は stderr に出すコールバックを渡し、従来の
    // stdout/stderr の出し分けを保つ
    void SetErrorCallback(LogCallback callback);

    // 画面の出どころを開き、指定のポートで listen を始める。ここまでは呼び出し側のスレッドで
    // 同期的に行う（モニタが開けない、ポートが使用中等はここで失敗が分かる）。
    // 成功したら、クライアントの待ち受け〜セッションのループを別スレッドで開始する
    bool Start(const ServerConfig& config, std::string* error);

    // バックグラウンドスレッドが終わるまでブロックする（致命的なエラーで止まったときだけ戻る。
    // CLI はこれを呼んで従来どおりプロセスを終了させる）。戻り値は終了コード（0/1）
    int Join();

    // 実行中のサーバーを止める。速やかに抜けて内部スレッドの終了を待つ（GUI 用）
    void Stop();

    bool IsRunning() const { return running_.load(); }

    ServerRunnerStats GetStats() const;

private:
    void ThreadMain();
    // 1 接続ぶん、画面の送信を始めて（複数画面の交渉と順番の開始を含む）、どれかが終わったら
    // 全画面を止めて畳む。いずれかの画面の出どころが復旧不能なら kSourceFailed
    SessionEnd RunConnection();
    // 画面の送信スレッド・受信スレッドから、ThreadMain の待ちを起こす
    void NotifyConnectionEvent();
    void Logf(const char* fmt, ...);
    void Errorf(const char* fmt, ...);
    void EmitLog(const std::string& line);
    void UpdateStats(const std::function<void(ServerRunnerStats&)>& mutator);
    // LAN 探索の待ち受けを止めて破棄する。thread_ を join した後に呼ぶ
    void StopDiscovery();

    LogCallback logCallback_;
    LogCallback errorCallback_;
    std::mutex logMutex_;

    std::thread thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> failed_{false};
    // timeBeginPeriod(1) の成否。Start() で立て、Stop()/デストラクタで畳む
    bool timerResolutionActive_ = false;

    // ThreadMain の中で構築し、Stop()/Join() から参照する。Start() が同期的に listen まで
    // 済ませてから thread_ を起動するので、スレッド開始後は他スレッドから読んでも安全
    // 画面ごとの送信（画面の出どころを持つ）。screens_[i] が screen_id i。screenKeys_[i] はその
    // モニタの key（screen_list に載せる）
    std::vector<std::unique_ptr<SessionScreen>> screens_;
    std::vector<std::string> screenKeys_;
    std::unique_ptr<Server> server_;
    // LAN 探索（docs/protocol.md「LAN 探索」）の待ち受け。bind アドレスがループバック以外のときだけ
    // Start() が作る。ThreadMain は抜けるときに停止を要求するだけで、join と破棄は Stop()/Join() が行う
    std::unique_ptr<DiscoveryResponder> discovery_;
    bool audioEnabled_ = false;

    // RunConnection の待ち（最初のフレームの送信、画面のループの終わり、複数画面の client_caps）
    std::mutex eventMutex_;
    std::condition_variable eventCv_;
    bool eventPending_ = false;

    mutable std::mutex statsMutex_;
    ServerRunnerStats stats_;
};

}  // namespace qvdp
