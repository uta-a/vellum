#pragma once

#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <vector>

#include "protocol.h"

// 複数画面（docs/protocol.md「複数画面」節、docs/phase9-design.md）のうち、OS に依存しない判定。
// --capture の一覧の解釈、交渉で使う画面数、screen_list の中身、クライアントから来た
// screen_id の扱い、モニタの key の整形をここに置き、ホストテストで確かめる。

namespace qvdp {

// --capture の monitor index の上限（ListMonitors の index。実在するかは開くときに確かめる）
constexpr int kMaxCaptureMonitorIndex = 255;

// "1,2" のようなカンマ区切りの monitor index の列を読む。1〜kMaxScreens 個、各 0〜255、重複なし。
// 書いた順が screen_id（先頭が screen 0）。違反なら error に英語 1 行を入れて false
bool ParseCaptureList(const std::string& text, std::vector<int>* indices, std::string* error);

// 既に数値になっている monitor index の列を検証する（ServerConfig を直接組み立てる GUI 用）。
// 条件は ParseCaptureList と同じ
bool ValidateCaptureList(const std::vector<int>& indices, std::string* error);

// client_caps（screen 0、bit1 付き）を受けたときの交渉の結果
struct ScreenNegotiation {
    bool sendScreenList = false;  // screen_list を送り、screen 0 以外も送ってよい
    size_t screenCount = 1;       // 使う画面の数（screen 0 を含む）。sendScreenList=false なら 1
};

// clientCapsFlags: screen 0 に届いた client_caps の flags。serverScreens: サーバーが持つ画面数。
// bit1 が無い・申告した最大画面数が 0 なら screen 0 だけ。そうでなければ
// min(申告, kMaxScreens, serverScreens) の画面を使う
ScreenNegotiation NegotiateScreens(uint32_t clientCapsFlags, size_t serverScreens);

// 使う画面（screen_id 0..count-1）の screen_list の中身。keys[i] が screen i の key
// （kMaxScreenKeyLen を超えるぶんは切り詰める。MakeMonitorKey を通していれば超えない）
std::vector<ScreenListEntry> MakeScreenListEntries(const std::vector<std::string>& keys,
                                                   size_t count);

// DisplayConfigGetDeviceInfo の monitorDevicePath（無ければ GDI のデバイス名）から、screen_list に
// 載せる key を作る。末尾のデバイスインターフェースの GUID（"#{...}"、どのモニタも同じ）を外し、
// それでも kMaxScreenKeyLen を超えれば、先頭と全体の FNV-1a（16 進 8 桁）をつないで収める
std::string MakeMonitorKey(const std::string& devicePath);

// 組み立て済みのパケット（ヘッダ付き）のヘッダの screen_id を書き換える。画面ごとのパケット
// （config、tile_batch、tile_hashes、hevc_frame）を screen 0 以外の画面から送るときに使う
void SetPacketScreenId(std::vector<uint8_t>* packet, uint32_t screenId);

// クライアントから届いたパケットの screen_id の扱い
enum class ScreenRoute {
    kDeliver,  // 今の一覧に載っている。その画面の状態に渡す
    kDrop,     // 一覧から削除済み。黙って捨てる（切断しない）
    kReject,   // 一度も一覧に載せていない。プロトコル違反として切断する
};

// 1 接続の中で使った screen_id の状態。screen 0 は接続中ずっと載っている。
// screen_id は接続中に再利用しない（削除済みの番号は Add できない）
class ScreenIdSet {
public:
    ScreenIdSet() { Reset(); }

    // 新しい接続。screen 0 だけが載っている状態に戻す
    void Reset();

    // 一覧に載せる。既に載っている・削除済みなら false
    bool Add(uint32_t screenId);

    // 一覧から外す（以後、その番号宛てのパケットは捨てる）。screen 0 と未登録の番号は何もしない
    void Remove(uint32_t screenId);

    ScreenRoute Route(uint32_t screenId) const;

private:
    std::set<uint32_t> active_;
    std::set<uint32_t> removed_;
};

}  // namespace qvdp
