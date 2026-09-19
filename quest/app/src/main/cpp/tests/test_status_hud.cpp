// 接続状態の表示（HUD）の判定を、GL / OpenXR なしでホスト上から検証する
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <cstring>

#include "status_hud.h"

namespace {

bool Contains(const std::string& text, const char* needle) {
    return text.find(needle) != std::string::npos;
}

void TestDescribeHudState() {
    // host 未設定なら静止画モード
    HudInput stillImage;
    stillImage.hostConfigured = false;
    const HudState still = DescribeHudState(stillImage);
    assert(still.kind == HudKind::kStillImage);

    // 接続中（host:port を表示）
    HudInput connecting;
    connecting.hostConfigured = true;
    connecting.host = "192.168.1.10";
    connecting.port = 9631;
    const HudState connectingState = DescribeHudState(connecting);
    assert(connectingState.kind == HudKind::kConnecting);
    assert(Contains(connectingState.text, "192.168.1.10"));
    assert(Contains(connectingState.text, "9631"));

    // 受信中（動画）
    HudInput receivingVideo = connecting;
    receivingVideo.connected = true;
    receivingVideo.receivingVideo = true;
    const HudState videoState = DescribeHudState(receivingVideo);
    assert(videoState.kind == HudKind::kReceiving);
    assert(Contains(videoState.text, "VIDEO"));

    // 受信中（タイル）
    HudInput receivingTiles = connecting;
    receivingTiles.connected = true;
    receivingTiles.receivingTiles = true;
    const HudState tilesState = DescribeHudState(receivingTiles);
    assert(tilesState.kind == HudKind::kReceiving);
    assert(Contains(tilesState.text, "TILES"));

    // 未接続で直近のエラーがあればエラー状態
    HudInput errored = connecting;
    errored.connected = false;
    errored.lastError = "server closed the connection";
    const HudState errorState = DescribeHudState(errored);
    assert(errorState.kind == HudKind::kError);
    assert(Contains(errorState.text, "SERVER CLOSED"));

    // 未接続でもエラーが無ければ接続中のまま
    HudInput noError = connecting;
    noError.connected = false;
    noError.lastError.clear();
    assert(DescribeHudState(noError).kind == HudKind::kConnecting);

    // 接続済み（status kConnected）だが config 未受信ならまだ接続中扱い
    HudInput connectedNoConfig = connecting;
    connectedNoConfig.connected = true;
    assert(DescribeHudState(connectedNoConfig).kind == HudKind::kConnecting);

    // LAN 探索中は、USB 側の接続失敗（エラー）より探索中の表示を優先する（英大文字と記号だけ）
    HudInput searching = connecting;
    searching.host = "127.0.0.1";
    searching.searchingLan = true;
    searching.lastError = "connect failed";
    const HudState searchingState = DescribeHudState(searching);
    assert(searchingState.kind == HudKind::kConnecting);
    assert(searchingState.text == "SEARCHING LAN / 127.0.0.1:9631");

    // つながったら探索中の表示は出さない
    HudInput searchingConnected = searching;
    searchingConnected.connected = true;
    searchingConnected.lastError.clear();
    const HudState connectedState = DescribeHudState(searchingConnected);
    assert(!Contains(connectedState.text, "SEARCHING"));
}

void TestHudTrackerHidesAfterReceiving() {
    HudTracker tracker;
    const int64_t base = 100ll * 1000 * 1000;  // 100秒（起動直後ではない値で桁あふれも兼ねて確認）

    HudInput receiving;
    receiving.hostConfigured = true;
    receiving.host = "10.0.0.1";
    receiving.port = 9631;
    receiving.connected = true;
    receiving.receivingTiles = true;

    // 受信中になった直後は見える
    HudState first = tracker.Update(receiving, base);
    assert(first.kind == HudKind::kReceiving);
    assert(first.visible);

    // 2.9 秒後はまだ見える
    HudState stillVisible = tracker.Update(receiving, base + 2900000);
    assert(stillVisible.visible);

    // 3 秒経つと隠れる
    HudState hidden = tracker.Update(receiving, base + 3000000);
    assert(!hidden.visible);

    // ずっと受信中のままなら隠れたまま
    HudState stillHidden = tracker.Update(receiving, base + 5000000);
    assert(!stillHidden.visible);
}

void TestHudTrackerRedisplaysOnStateChange() {
    HudTracker tracker;
    const int64_t base = 200ll * 1000 * 1000;

    HudInput receiving;
    receiving.hostConfigured = true;
    receiving.host = "10.0.0.1";
    receiving.port = 9631;
    receiving.connected = true;
    receiving.receivingTiles = true;

    tracker.Update(receiving, base);
    HudState hidden = tracker.Update(receiving, base + 4000000);
    assert(!hidden.visible);

    // 切断してエラーになったら、たとえ同じ「非表示にする種類」ではなくても見える
    HudInput errored = receiving;
    errored.connected = false;
    errored.receivingTiles = false;
    errored.lastError = "connect failed";
    HudState errorState = tracker.Update(errored, base + 4100000);
    assert(errorState.kind == HudKind::kError);
    assert(errorState.visible);

    // 再び受信中になったら、また 3 秒間は見える（受信を開始した時刻がリセットされる）
    HudState receivingAgain = tracker.Update(receiving, base + 4200000);
    assert(receivingAgain.kind == HudKind::kReceiving);
    assert(receivingAgain.visible);
    HudState stillVisible = tracker.Update(receiving, base + 4200000 + 2900000);
    assert(stillVisible.visible);
    HudState hiddenAgain = tracker.Update(receiving, base + 4200000 + 3000000);
    assert(!hiddenAgain.visible);
}

}  // namespace

int main() {
    TestDescribeHudState();
    TestHudTrackerHidesAfterReceiving();
    TestHudTrackerRedisplaysOnStateChange();
    std::printf("test_status_hud: ok\n");
    return 0;
}
