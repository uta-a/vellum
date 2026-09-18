// パケットのシリアライズ / デシリアライズと、不正入力の弾き方を確認する
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <vector>

#include "protocol.h"

using namespace qvdp;

namespace {

void TestHeaderLayout() {
    PacketHeader header;
    header.type = kTypeTileBatch;
    header.codec = kCodecLz4;
    header.frameSeq = 0x1234;
    header.payloadLen = 0x00ABCDEF;
    header.screenId = 0;

    std::vector<uint8_t> bytes;
    WriteHeader(bytes, header);
    assert(bytes.size() == kHeaderSize);
    // magic は 'Q','V','D','P' の順で並ぶ（リトルエンディアンの 0x50445651）
    assert(bytes[0] == 'Q' && bytes[1] == 'V' && bytes[2] == 'D' && bytes[3] == 'P');
    assert(bytes[4] == kTypeTileBatch);
    assert(bytes[5] == kCodecLz4);
    assert(bytes[6] == 0x34 && bytes[7] == 0x12);
    assert(GetU32(bytes.data() + 8) == 0x00ABCDEFu);
    assert(GetU32(bytes.data() + 12) == 0u);

    PacketHeader parsed;
    assert(ParseHeader(bytes.data(), bytes.size(), &parsed));
    assert(parsed.type == header.type);
    assert(parsed.codec == header.codec);
    assert(parsed.frameSeq == header.frameSeq);
    assert(parsed.payloadLen == header.payloadLen);
    assert(parsed.screenId == 0);

    // 短い / magic 不一致 / payload_len 超過は弾く
    assert(!ParseHeader(bytes.data(), kHeaderSize - 1, &parsed));
    std::vector<uint8_t> broken = bytes;
    broken[0] = 'X';
    assert(!ParseHeader(broken.data(), broken.size(), &parsed));
    std::vector<uint8_t> tooLong;
    PacketHeader big = header;
    big.payloadLen = kMaxPayloadLen + 1;
    WriteHeader(tooLong, big);
    assert(!ParseHeader(tooLong.data(), tooLong.size(), &parsed));
    // ちょうど 32MiB は通す
    std::vector<uint8_t> limit;
    big.payloadLen = kMaxPayloadLen;
    WriteHeader(limit, big);
    assert(ParseHeader(limit.data(), limit.size(), &parsed));
}

void TestConfigRoundTrip() {
    const std::vector<uint8_t> packet = BuildConfig(1280, 800, 64, 20, 13, 7);
    PacketHeader header;
    assert(ParseHeader(packet.data(), packet.size(), &header));
    assert(header.type == kTypeConfig);
    assert(header.codec == kCodecRaw);
    assert(header.frameSeq == 7);
    assert(header.payloadLen == 12);
    assert(packet.size() == kHeaderSize + header.payloadLen);

    ConfigInfo info;
    assert(ParseConfig(packet.data() + kHeaderSize, header.payloadLen, &info));
    assert(info.width == 1280 && info.height == 800);
    assert(info.tileSize == 64);
    assert(info.tilesX == 20 && info.tilesY == 13);
    assert(!ParseConfig(packet.data() + kHeaderSize, 11, &info));
}

void TestTileBatchRoundTrip() {
    std::vector<TilePayload> tiles(3);
    for (size_t i = 0; i < tiles.size(); ++i) {
        tiles[i].index.x = static_cast<uint16_t>(i * 3);
        tiles[i].index.y = static_cast<uint16_t>(i);
        tiles[i].data.resize(i * 5 + 1);
        for (size_t j = 0; j < tiles[i].data.size(); ++j) {
            tiles[i].data[j] = static_cast<uint8_t>(i * 17 + j);
        }
    }

    const std::vector<uint8_t> packet = BuildTileBatch(tiles.data(), tiles.size(), kCodecLz4, 42);
    PacketHeader header;
    assert(ParseHeader(packet.data(), packet.size(), &header));
    assert(header.type == kTypeTileBatch);
    assert(header.codec == kCodecLz4);
    assert(header.frameSeq == 42);
    assert(packet.size() == kHeaderSize + header.payloadLen);

    std::vector<TilePayload> parsed;
    assert(ParseTileBatch(packet.data() + kHeaderSize, header.payloadLen, 20, 13, &parsed));
    assert(parsed.size() == tiles.size());
    for (size_t i = 0; i < tiles.size(); ++i) {
        assert(parsed[i].index == tiles[i].index);
        assert(parsed[i].data == tiles[i].data);
    }

    // タイル 0 個の batch も形として成り立つ
    const std::vector<uint8_t> empty = BuildTileBatch(nullptr, 0, kCodecRaw, 1);
    assert(ParseHeader(empty.data(), empty.size(), &header));
    assert(header.payloadLen == 4);
    assert(ParseTileBatch(empty.data() + kHeaderSize, header.payloadLen, 20, 13, &parsed));
    assert(parsed.empty());

    // data_len が残りを超える / tile_x が範囲外 / 末尾に余りがある、はすべて不正
    std::vector<uint8_t> payload(packet.begin() + kHeaderSize, packet.end());
    std::vector<uint8_t> broken = payload;
    broken[4 + 4] = 0xff;  // 先頭タイルの data_len を壊す
    broken[4 + 5] = 0xff;
    assert(!ParseTileBatch(broken.data(), broken.size(), 20, 13, &parsed));

    broken = payload;
    broken[4] = 0xff;  // tile_x = 0xffff
    broken[5] = 0xff;
    assert(!ParseTileBatch(broken.data(), broken.size(), 20, 13, &parsed));

    broken = payload;
    broken.push_back(0);
    assert(!ParseTileBatch(broken.data(), broken.size(), 20, 13, &parsed));

    assert(!ParseTileBatch(payload.data(), 3, 20, 13, &parsed));
}

void TestTileHashesRoundTrip() {
    std::vector<uint32_t> hashes;
    for (uint32_t i = 0; i < 260; ++i) {
        hashes.push_back(i * 2654435761u);
    }
    const std::vector<uint8_t> packet = BuildTileHashes(hashes, 9);
    PacketHeader header;
    assert(ParseHeader(packet.data(), packet.size(), &header));
    assert(header.type == kTypeTileHashes);
    assert(header.payloadLen == 4 + hashes.size() * 4);

    std::vector<uint32_t> parsed;
    assert(ParseTileHashes(packet.data() + kHeaderSize, header.payloadLen, &parsed));
    assert(parsed == hashes);
    assert(!ParseTileHashes(packet.data() + kHeaderSize, header.payloadLen - 1, &parsed));
}

void TestResendReqRoundTrip() {
    std::vector<TileIndex> tiles;
    tiles.push_back({0, 0});
    tiles.push_back({19, 12});
    tiles.push_back({5, 7});

    const std::vector<uint8_t> packet = BuildResendReq(tiles, 3);
    PacketHeader header;
    assert(ParseHeader(packet.data(), packet.size(), &header));
    assert(header.type == kTypeResendReq);
    assert(header.payloadLen == 4 + tiles.size() * 4);

    std::vector<TileIndex> parsed;
    assert(ParseResendReq(packet.data() + kHeaderSize, header.payloadLen, 20, 13, &parsed));
    assert(parsed == tiles);

    // count=0 は全画面要求。空リストで成功する
    const std::vector<uint8_t> all = BuildResendReq({}, 0);
    assert(ParseResendReq(all.data() + kHeaderSize, all.size() - kHeaderSize, 20, 13, &parsed));
    assert(parsed.empty());

    std::vector<uint8_t> payload(packet.begin() + kHeaderSize, packet.end());

    // 長さが count と合わない
    std::vector<uint8_t> broken = payload;
    broken.pop_back();
    assert(!ParseResendReq(broken.data(), broken.size(), 20, 13, &parsed));

    // count がタイル総数を超える
    broken = payload;
    broken[0] = 0xff;
    broken[1] = 0xff;
    broken[2] = 0xff;
    broken[3] = 0xff;
    assert(!ParseResendReq(broken.data(), broken.size(), 20, 13, &parsed));

    // タイル座標が範囲外
    broken = payload;
    broken[4 + 4] = 20;  // tile_x = 20（tilesX=20 なので範囲外）
    broken[4 + 5] = 0;
    assert(!ParseResendReq(broken.data(), broken.size(), 20, 13, &parsed));

    broken = payload;
    broken[4 + 6] = 13;  // tile_y = 13（tilesY=13 なので範囲外）
    broken[4 + 7] = 0;
    assert(!ParseResendReq(broken.data(), broken.size(), 20, 13, &parsed));

    // payload が短すぎる
    assert(!ParseResendReq(payload.data(), 3, 20, 13, &parsed));
}

void TestPingPong() {
    // 上位 32bit まで使う値で、u64 のバイト順（リトルエンディアン）を確かめる
    const uint64_t time = 0x0123456789abcdefull;
    const std::vector<uint8_t> ping = BuildPing(time, 5);
    PacketHeader header;
    assert(ParseHeader(ping.data(), ping.size(), &header));
    assert(header.type == kTypePing);
    assert(header.codec == kCodecRaw);
    assert(header.frameSeq == 5);
    assert(header.payloadLen == kPingPayloadLen);
    assert(header.screenId == 0);
    assert(ping.size() == kHeaderSize + kPingPayloadLen);
    assert(ping[kHeaderSize] == 0xef && ping[kHeaderSize + 7] == 0x01);

    // クライアントは payload をそのまま返す
    const std::vector<uint8_t> pong = BuildPong(time, 6);
    assert(ParseHeader(pong.data(), pong.size(), &header));
    assert(header.type == kTypePong);
    assert(header.payloadLen == kPingPayloadLen);
    assert(std::vector<uint8_t>(pong.begin() + kHeaderSize, pong.end()) ==
           std::vector<uint8_t>(ping.begin() + kHeaderSize, ping.end()));

    uint64_t parsed = 0;
    assert(ParsePong(pong.data() + kHeaderSize, kPingPayloadLen, &parsed));
    assert(parsed == time);

    // payload_len は 8 ちょうどでなければ不正
    assert(!ParsePong(pong.data() + kHeaderSize, kPingPayloadLen - 1, &parsed));
    std::vector<uint8_t> longer(pong.begin() + kHeaderSize, pong.end());
    longer.push_back(0);
    assert(!ParsePong(longer.data(), longer.size(), &parsed));
    assert(!ParsePong(nullptr, 0, &parsed));
}

void TestPingHistory() {
    PingHistory history;
    uint64_t rtt = 0;

    // 送っていない時刻は数えない
    assert(!history.Match(1000, 2000, &rtt));

    history.Add(1000);
    history.Add(2000);
    // 未来の時刻は数えない（送った時刻と一致していても、now より後なら不正）
    assert(!history.Match(2000, 1500, &rtt));
    assert(history.Match(1000, 1250, &rtt));
    assert(rtt == 250);
    // 同じ ping への 2 度目の pong は数えない
    assert(!history.Match(1000, 1300, &rtt));
    assert(history.Match(2000, 2600, &rtt));
    assert(rtt == 600);

    // kPingHistory 件を超えたら古いものから忘れる
    for (uint64_t i = 0; i < kPingHistory + 1; ++i) {
        history.Add(10000 + i);
    }
    assert(!history.Match(10000, 20000, &rtt));
    assert(history.Match(10001, 20000, &rtt));
    assert(history.Match(10000 + kPingHistory, 20000, &rtt));
    assert(rtt == 20000 - (10000 + kPingHistory));
}

void TestBatchAck() {
    const std::vector<uint8_t> packet = BuildBatchAck(0xabcd);
    PacketHeader header;
    assert(ParseHeader(packet.data(), packet.size(), &header));
    assert(header.type == kTypeBatchAck);
    assert(header.codec == kCodecRaw);
    assert(header.payloadLen == kBatchAckPayloadLen);
    assert(header.screenId == 0);
    assert(packet.size() == kHeaderSize + kBatchAckPayloadLen);
    // frame_seq（リトルエンディアン）に続けて reserved=0
    assert(packet[kHeaderSize] == 0xcd && packet[kHeaderSize + 1] == 0xab);
    assert(packet[kHeaderSize + 2] == 0 && packet[kHeaderSize + 3] == 0);

    uint16_t frameSeq = 0;
    assert(ParseBatchAck(packet.data() + kHeaderSize, kBatchAckPayloadLen, &frameSeq));
    assert(frameSeq == 0xabcd);

    // payload_len は 4 ちょうどでなければ不正。失敗しても出力は書き換えない
    frameSeq = 7;
    assert(!ParseBatchAck(packet.data() + kHeaderSize, kBatchAckPayloadLen - 1, &frameSeq));
    std::vector<uint8_t> longer(packet.begin() + kHeaderSize, packet.end());
    longer.push_back(0);
    assert(!ParseBatchAck(longer.data(), longer.size(), &frameSeq));
    assert(!ParseBatchAck(nullptr, 0, &frameSeq));
    assert(frameSeq == 7);
}

void TestBatchAckTrackerInOrder() {
    BatchAckTracker tracker;
    assert(tracker.UnackedFrames() == 0);
    assert(tracker.UnackedPackets() == 0);
    assert(tracker.UnackedBytes() == 0);

    tracker.AddFrame(10, {100});
    tracker.AddFrame(11, {200});
    assert(tracker.UnackedFrames() == 2);
    assert(tracker.UnackedPackets() == 2);
    assert(tracker.UnackedBytes() == 300);

    // 送った順に確認される
    assert(tracker.Ack(10));
    assert(tracker.UnackedFrames() == 1);
    assert(tracker.UnackedBytes() == 200);
    assert(tracker.Ack(11));
    assert(tracker.UnackedFrames() == 0);
    assert(tracker.UnackedPackets() == 0);
    assert(tracker.UnackedBytes() == 0);

    // パケットのないフレームは記録しない
    tracker.AddFrame(12, {});
    assert(tracker.UnackedFrames() == 0);
    assert(tracker.UnackedPackets() == 0);
}

void TestBatchAckTrackerRejects() {
    BatchAckTracker tracker;
    // 何も送っていないのに届いた batch_ack は仕様違反
    assert(!tracker.Ack(0));

    tracker.AddFrame(5, {64});
    tracker.AddFrame(6, {32});
    // 先頭（5）を飛ばした batch_ack は仕様違反。記録はそのまま残る
    assert(!tracker.Ack(6));
    assert(tracker.UnackedFrames() == 2);
    assert(tracker.UnackedPackets() == 2);
    assert(tracker.UnackedBytes() == 96);
    assert(tracker.Ack(5));
    assert(tracker.Ack(6));
    // 取り除いた後の余分な batch_ack も仕様違反
    assert(!tracker.Ack(6));

    // 切断で捨てたら、以前の frame_seq の batch_ack は受け付けない
    tracker.AddFrame(7, {10, 20});
    tracker.Clear();
    assert(tracker.UnackedFrames() == 0);
    assert(tracker.UnackedBytes() == 0);
    assert(!tracker.Ack(7));
}

void TestBatchAckTrackerWrap() {
    BatchAckTracker tracker;
    // frame_seq は u16 でラップする。0xffff の次の 0 は別のフレーム
    tracker.AddFrame(0xffff, {1});
    tracker.AddFrame(0, {2});
    assert(tracker.UnackedFrames() == 2);
    assert(!tracker.Ack(0));
    assert(tracker.Ack(0xffff));
    assert(tracker.UnackedFrames() == 1);
    assert(tracker.Ack(0));
    assert(tracker.UnackedFrames() == 0);

    // 65536 フレーム離れて frame_seq が同じでも、別のフレームとして数える
    tracker.AddFrame(3, {1});
    tracker.AddFrame(3, {1});
    assert(tracker.UnackedFrames() == 2);
    assert(tracker.Ack(3));
    assert(tracker.UnackedFrames() == 1);
    assert(tracker.Ack(3));
    assert(tracker.UnackedFrames() == 0);
}

void TestBatchAckTrackerSplitFrame() {
    BatchAckTracker tracker;
    // 1 フレームが lz4 と raw の 2 パケットに分かれた。batch_ack はパケットごとに 1 つ
    tracker.AddFrame(20, {1000, 4000});
    assert(tracker.UnackedFrames() == 1);
    assert(tracker.UnackedPackets() == 2);
    assert(tracker.UnackedBytes() == 5000);
    tracker.AddFrame(21, {300});
    assert(tracker.UnackedFrames() == 2);

    // 1 つ目の batch_ack ではフレーム 20 はまだ残る
    assert(tracker.Ack(20));
    assert(tracker.UnackedFrames() == 2);
    assert(tracker.UnackedPackets() == 2);
    assert(tracker.UnackedBytes() == 4300);
    // 2 つ目で 20 が片付く
    assert(tracker.Ack(20));
    assert(tracker.UnackedFrames() == 1);
    assert(tracker.UnackedBytes() == 300);
    // 20 の 3 つ目はない
    assert(!tracker.Ack(20));
    assert(tracker.Ack(21));
    assert(tracker.UnackedFrames() == 0);
}

}  // namespace

int main() {
    TestHeaderLayout();
    TestConfigRoundTrip();
    TestTileBatchRoundTrip();
    TestTileHashesRoundTrip();
    TestResendReqRoundTrip();
    TestPingPong();
    TestPingHistory();
    TestBatchAck();
    TestBatchAckTrackerInOrder();
    TestBatchAckTrackerRejects();
    TestBatchAckTrackerWrap();
    TestBatchAckTrackerSplitFrame();
    std::printf("test_protocol: ok\n");
    return 0;
}
