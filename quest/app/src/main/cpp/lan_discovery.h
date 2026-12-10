#pragma once

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "connection_store.h"
#include "discovery_protocol.h"

struct DiscoveredHost {
    std::string host;
    int port = 9631;
    std::string name;
    uint8_t osKind = qvdp::kOsKindUnknown;
    int64_t lastSeenMs = 0;
};

// LAN 探索（docs/protocol.md「LAN 探索」）の問い合わせを出して返事を受け取る小さなスレッド。
// SetActive(true) の間だけ 2 秒ごとに UDP 9631 へブロードキャストし（255.255.255.255 と、
// 上がっている IPv4 インターフェースのサブネットのブロードキャスト）、プライベート範囲の送り元から
// 届いた正しい返事（nonce が一致するもの）だけを「送り元 IP + 返事の TCP ポート」として渡す。
// どこへつなぐか・いつ保存するかは connection_store の LanEndpointSelector が決める（main.cpp）。
//
// 返事は認証されない（同じ LAN の第三者が偽の返事を返せる）。docs/protocol.md の信頼境界を参照
class LanDiscovery {
public:
    // スレッドを起動する（最初は止まっている）。起動できなければ false
    bool Init();
    void Shutdown();

    // 問い合わせを出すか。false にするとソケットを閉じ、まだ取り出していない返事も捨てる。
    // セッションの停止・一時停止中や、接続済み・明示値のときは false にする
    void SetActive(bool active);

    // 前回取り出してから届いた返事のうち最新のものを取り出す。無ければ false
    bool TakeReply(ConnectionEndpoint* endpoint);

    // 直近 12 秒以内に見つかった LAN ホスト一覧（Host Picker Card 表示用）
    std::vector<DiscoveredHost> Hosts() const;

private:
    void ThreadMain();

    std::thread thread_;
    mutable std::mutex mutex_;
    std::condition_variable wake_;
    bool stop_ = false;
    bool active_ = false;
    bool hasReply_ = false;
    ConnectionEndpoint reply_;
    std::vector<DiscoveredHost> hosts_;
};
