// 複数画面（docs/protocol.md「複数画面」節）の OS 非依存の判定を確認する:
// --capture の一覧、交渉で使う画面数、screen_list の中身、クライアントから来た screen_id の扱い、
// モニタの key の整形
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <string>
#include <vector>

#include "multi_screen.h"
#include "protocol.h"

using namespace qvdp;

namespace {

void TestParseCaptureList() {
    std::vector<int> indices;
    std::string error;

    // 単一の index は今までどおり
    assert(ParseCaptureList("0", &indices, &error));
    assert(indices == std::vector<int>({0}));
    assert(ParseCaptureList("1", &indices, &error));
    assert(indices == std::vector<int>({1}));

    // 書いた順が screen_id（先頭が screen 0）
    assert(ParseCaptureList("1,2", &indices, &error));
    assert(indices == std::vector<int>({1, 2}));
    assert(ParseCaptureList("2,0,1", &indices, &error));
    assert(indices == std::vector<int>({2, 0, 1}));
    assert(ParseCaptureList("255", &indices, &error));
    assert(indices == std::vector<int>({255}));

    // 失敗しても indices は変えない
    const std::vector<int> before = indices;
    const char* const bad[] = {
        "",         // 空
        ",",        // 空の要素
        "1,",       // 末尾が空
        ",1",       // 先頭が空
        "1,,2",     // 途中が空
        "1,1",      // 重複
        "0,1,0",    // 重複
        "0,1,2,3",  // 4 つ以上
        "256",      // 範囲外
        "99999999999999999999",  // 桁あふれ
        "-1",       // 負
        "+1",       // 符号
        "1, 2",     // 空白
        "a",        // 数字でない
        "0x1",      // 16 進
    };
    for (const char* text : bad) {
        error.clear();
        assert(!ParseCaptureList(text, &indices, &error));
        assert(!error.empty());
        assert(indices == before);
    }

    assert(ValidateCaptureList({0}, &error));
    assert(ValidateCaptureList({3, 1, 2}, &error));
    assert(!ValidateCaptureList({}, &error));
    assert(!ValidateCaptureList({-1}, &error));
    assert(!ValidateCaptureList({256}, &error));
    assert(!ValidateCaptureList({1, 1}, &error));
    assert(!ValidateCaptureList({0, 1, 2, 3}, &error));
}

uint32_t Caps(bool multi, uint32_t maxScreens, bool hevc = true) {
    return (hevc ? kClientCapHevc : 0u) | (multi ? kClientCapMultiScreen : 0u) |
           (maxScreens << kClientCapMaxScreensShift);
}

void TestNegotiateScreens() {
    // bit1 が無ければ（旧クライアント）、最大画面数が書いてあっても screen 0 だけ
    ScreenNegotiation n = NegotiateScreens(Caps(false, 3), 3);
    assert(!n.sendScreenList && n.screenCount == 1);
    n = NegotiateScreens(kClientCapHevc, 2);
    assert(!n.sendScreenList && n.screenCount == 1);
    n = NegotiateScreens(0, 2);
    assert(!n.sendScreenList && n.screenCount == 1);

    // bit1 があっても最大画面数が 0 なら screen_list を送れない（count は申告以下）
    n = NegotiateScreens(Caps(true, 0), 3);
    assert(!n.sendScreenList && n.screenCount == 1);

    // min(申告, 3, サーバーの画面数)
    n = NegotiateScreens(Caps(true, 3), 2);
    assert(n.sendScreenList && n.screenCount == 2);
    n = NegotiateScreens(Caps(true, 2), 3);
    assert(n.sendScreenList && n.screenCount == 2);
    n = NegotiateScreens(Caps(true, 1), 3);
    assert(n.sendScreenList && n.screenCount == 1);
    n = NegotiateScreens(Caps(true, 255), 3);
    assert(n.sendScreenList && n.screenCount == 3);
    n = NegotiateScreens(Caps(true, 200, false), 5);
    assert(n.sendScreenList && n.screenCount == kMaxScreens);
    // bit0（HEVC）は結果に関係しない
    n = NegotiateScreens(Caps(true, 2, false), 2);
    assert(n.sendScreenList && n.screenCount == 2);
    // 上位 16 ビットのごみは最大画面数に混ざらない
    n = NegotiateScreens(Caps(true, 2) | 0xffff0000u, 3);
    assert(n.sendScreenList && n.screenCount == 2);
}

void TestScreenListEntries() {
    const std::vector<std::string> keys = {"\\\\?\\DISPLAY#AAA0001#1&1&0&UID1", "key-one",
                                           "key-two"};
    std::vector<ScreenListEntry> entries = MakeScreenListEntries(keys, 2);
    assert(entries.size() == 2);
    assert(entries[0].screenId == 0);
    assert(std::string(entries[0].key.begin(), entries[0].key.end()) == keys[0]);
    assert(entries[1].screenId == 1);
    assert(std::string(entries[1].key.begin(), entries[1].key.end()) == "key-one");

    entries = MakeScreenListEntries(keys, 3);
    assert(entries.size() == 3);
    assert(entries[2].screenId == 2);

    // kMaxScreens を超えて頼んでも 3 つまで。key が足りなければ空
    entries = MakeScreenListEntries(keys, 5);
    assert(entries.size() == kMaxScreens);
    entries = MakeScreenListEntries({"only"}, 2);
    assert(entries.size() == 2 && entries[1].key.empty());

    // 長すぎる key は切り詰める
    entries = MakeScreenListEntries({std::string(100, 'k')}, 1);
    assert(entries[0].key.size() == kMaxScreenKeyLen);

    // 組み立てた screen_list のバイト列（count、各画面の screen_id・key_len・key）
    entries = MakeScreenListEntries(keys, 2);
    const std::vector<uint8_t> packet = BuildScreenList(entries, 0);
    PacketHeader header;
    assert(ParseHeader(packet.data(), packet.size(), &header));
    assert(header.type == kTypeScreenList && header.screenId == 0);
    const uint8_t* p = packet.data() + kHeaderSize;
    assert(GetU32(p) == 2);
    p += 4;
    for (size_t i = 0; i < 2; ++i) {
        assert(GetU32(p) == i);
        const size_t keyLen = p[4];
        assert(keyLen == entries[i].key.size());
        assert(std::string(p + 8, p + 8 + keyLen) == (i == 0 ? keys[0] : keys[1]));
        p += 8 + keyLen;
    }
    assert(p == packet.data() + packet.size());
}

void TestMonitorKey() {
    // 末尾のインターフェース GUID を外す
    const std::string path =
        "\\\\?\\DISPLAY#GSM5B09#5&1a2b3c4d&0&UID4353#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}";
    const std::string key = MakeMonitorKey(path);
    assert(key == "\\\\?\\DISPLAY#GSM5B09#5&1a2b3c4d&0&UID4353");
    assert(key.size() <= kMaxScreenKeyLen);

    // GDI のデバイス名（フォールバック）はそのまま
    assert(MakeMonitorKey("\\\\.\\DISPLAY2") == "\\\\.\\DISPLAY2");

    // GUID を外しても長すぎれば、先頭 + 全体のハッシュで 64 バイトに収める（同じ入力なら同じ）
    const std::string longA = "\\\\?\\DISPLAY#" + std::string(80, 'a') + "#UID1";
    const std::string longB = "\\\\?\\DISPLAY#" + std::string(80, 'a') + "#UID2";
    const std::string keyA = MakeMonitorKey(longA);
    const std::string keyB = MakeMonitorKey(longB);
    assert(keyA.size() == kMaxScreenKeyLen && keyB.size() == kMaxScreenKeyLen);
    assert(keyA == MakeMonitorKey(longA));
    assert(keyA != keyB);
}

void TestSetPacketScreenId() {
    std::vector<uint8_t> packet = BuildKeyframeReq(7);
    SetPacketScreenId(&packet, 0x01020304u);
    PacketHeader header;
    assert(ParseHeader(packet.data(), packet.size(), &header));
    assert(header.screenId == 0x01020304u);
    assert(header.type == kTypeKeyframeReq && header.frameSeq == 7 && header.payloadLen == 0);
    SetPacketScreenId(&packet, 2);
    assert(ParseHeader(packet.data(), packet.size(), &header) && header.screenId == 2);
    // ヘッダに満たないバイト列は触らない
    std::vector<uint8_t> shortPacket(4, 0xaa);
    SetPacketScreenId(&shortPacket, 1);
    assert(shortPacket == std::vector<uint8_t>(4, 0xaa));
}

void TestScreenIdSet() {
    ScreenIdSet ids;
    // 接続直後は screen 0 だけ。一度も一覧に載せていない番号は違反（切断）
    assert(ids.Route(0) == ScreenRoute::kDeliver);
    assert(ids.Route(1) == ScreenRoute::kReject);
    assert(ids.Route(0xffffffffu) == ScreenRoute::kReject);

    assert(ids.Add(1));
    assert(ids.Add(2));
    assert(!ids.Add(1));  // 既に載っている
    assert(!ids.Add(0));
    assert(ids.Route(1) == ScreenRoute::kDeliver);
    assert(ids.Route(2) == ScreenRoute::kDeliver);
    assert(ids.Route(3) == ScreenRoute::kReject);

    // 削除済みの番号宛ての batch_ack などは捨てる（切断しない）。番号は再利用しない
    ids.Remove(2);
    assert(ids.Route(2) == ScreenRoute::kDrop);
    assert(!ids.Add(2));
    assert(ids.Route(2) == ScreenRoute::kDrop);

    // screen 0 は外れない。未登録の番号を外しても何も起きない
    ids.Remove(0);
    assert(ids.Route(0) == ScreenRoute::kDeliver);
    ids.Remove(7);
    assert(ids.Route(7) == ScreenRoute::kReject);

    // 新しい接続では screen 0 だけに戻り、前の接続の番号はまた使える
    ids.Reset();
    assert(ids.Route(1) == ScreenRoute::kReject);
    assert(ids.Route(2) == ScreenRoute::kReject);
    assert(ids.Add(2));
    assert(ids.Route(2) == ScreenRoute::kDeliver);
}

}  // namespace

int main() {
    TestParseCaptureList();
    TestNegotiateScreens();
    TestScreenListEntries();
    TestMonitorKey();
    TestSetPacketScreenId();
    TestScreenIdSet();
    std::printf("test_multi_screen: ok\n");
    return 0;
}
