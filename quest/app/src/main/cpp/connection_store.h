#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

// 接続先（QVDP サーバーの host / port）の決め方と保存形式。GL / OpenXR / Android に依存しない
// （ホストテスト quest/app/src/main/cpp/tests から単体で呼べるようにする）。ファイルの読み書きは main.cpp 側

// debug.vellum.host が未設定で、保存された接続先も無いときの接続先（USB の adb reverse で PC につながる）
constexpr const char* kDefaultHost = "127.0.0.1";
constexpr int kDefaultPort = 9631;
// connection.txt として読む最大サイズ。これより大きいファイルは壊れているとみなす
constexpr size_t kMaxConnectionFileBytes = 1024;

// 保存する接続先（internalDataPath/connection.txt）
struct ConnectionEndpoint {
    std::string host;
    int port = kDefaultPort;

    bool operator==(const ConnectionEndpoint& other) const { return host == other.host && port == other.port; }
    bool operator!=(const ConnectionEndpoint& other) const { return !(*this == other); }
};

// setprop の値をそのまま getaddrinfo に渡さないよう、ホスト名 / IPv4 / IPv6 リテラルに現れる文字だけ通す
bool IsPlausibleHost(const std::string& host);

// debug.vellum.host の生の値の分類
enum class HostProperty {
    kUnset,       // 空（未設定、または GUI の「切断」で '' にされた）
    kStillImage,  // "none"（静止画モード）
    kInvalid,     // ホストに現れない文字を含む（無視して静止画モードにする）
    kExplicit,    // 有効なホストが明示されている（保存の対象）
};
HostProperty ClassifyHostProperty(const std::string& value);

struct ResolvedEndpoint {
    std::string host;           // 空なら静止画モード
    int port = kDefaultPort;
    bool explicitHost = false;  // debug.vellum.host の明示値を使った（保存の対象）
};

// 接続先を「setprop の明示値 > 保存値 > 既定（kDefaultHost）」の順で決める。
// hostProperty は debug.vellum.host の生の値、port は debug.vellum.port（未設定なら kDefaultPort、1〜65535 に
// 丸め済み）。saved は保存された接続先（無ければ nullptr）。
// - 明示値: そのホストと port
// - 空: 保存があれば保存したホストとポート、無ければ kDefaultHost と port
// - "none" と不正な値: 静止画モード（host は空。保存値には落とさない）
ResolvedEndpoint ResolveEndpoint(const std::string& hostProperty, int port, const ConnectionEndpoint* saved);

// resolved を保存し直す必要があるか（明示値で、保存が無い・保存と違うときだけ true）
bool ShouldSaveConnection(const ResolvedEndpoint& resolved, const ConnectionEndpoint* saved);

// 保存形式（key=value のテキスト、version 付き）
std::string SerializeConnection(const ConnectionEndpoint& endpoint);
// text を読んで out に入れる。知らない版・ホストが無い / 不正・ポートが範囲外なら false（out は変えない）
bool ParseConnection(const std::string& text, ConnectionEndpoint* out);

// LAN 探索（docs/protocol.md「LAN 探索」）で見つかった接続先へ切り替えてから、つながらずに諦めるまでの時間
// （NetClient の接続タイムアウト 3 秒と再接続の間隔 1 秒より長くとる）
constexpr int64_t kLanCandidateConnectGraceMs = 6000;
// 諦めた接続先から返事が来ても無視する時間（その間は保存値 / 既定＝USB への接続を試す）
constexpr int64_t kLanCandidateRetryAfterMs = 30000;

// LanEndpointSelector::Update の入力。main.cpp が params のポーリングごとに組み立てる
struct LanDiscoveryInput {
    bool hostExplicit = false;      // debug.vellum.host の明示値を使っている（探索しない）
    ConnectionEndpoint base;        // setprop / 保存値 / 既定から決めた接続先。host が空なら静止画モード
    bool connected = false;         // NetClient が接続済み
    ConnectionEndpoint connectedTo; // connected のときの接続先
    bool hasReply = false;          // 前回からの間に探索の返事があった
    ConnectionEndpoint reply;       // 返事の送り元 IP と TCP ポート（送り元がプライベート範囲のものだけ）
    int64_t nowMs = 0;              // 単調増加の時刻（ミリ秒）
};

struct LanDiscoveryDecision {
    bool search = false;        // 問い合わせを出すか
    ConnectionEndpoint target;  // NetClient に渡す接続先（host が空なら静止画モード）
    bool save = false;          // target を connection.txt に保存する（探索で見つけた接続先につながった）
};

// 探索で見つかった接続先（候補）の扱いを決める。OS に依存しない。
// - 探索するのは、明示値が無く（静止画モードでもなく）、まだつながっていない間だけ
// - 返事が来たら、その接続先（base と違えば）を候補にして NetClient をそちらへ向ける
// - 候補につながったら保存する。保存値として base に戻ってきたら候補は役目を終える
// - 候補へ切り替えてから kLanCandidateConnectGraceMs 以内につながらなければ諦めて base に戻り、
//   kLanCandidateRetryAfterMs の間はその接続先の返事を無視する（偽の返事・TCP だけ塞がれた PC で
//   USB へのフォールバックが止まらないように）
class LanEndpointSelector {
public:
    LanDiscoveryDecision Update(const LanDiscoveryInput& input);

private:
    bool hasCandidate_ = false;
    ConnectionEndpoint candidate_;
    int64_t candidateSinceMs_ = 0;
    bool hasRejected_ = false;
    ConnectionEndpoint rejected_;
    int64_t rejectedUntilMs_ = 0;
};
