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

}  // namespace

int main() {
    TestHeaderLayout();
    TestConfigRoundTrip();
    TestTileBatchRoundTrip();
    TestTileHashesRoundTrip();
    TestResendReqRoundTrip();
    std::printf("test_protocol: ok\n");
    return 0;
}
