// Quest 側の受信パス（ヘッダ・config・tile_batch・tile_hashes・ping の解析）を、
// ソケットなしでホスト上から検証する。untrusted なバイト列を弾けることが主目的
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "net_protocol.h"
#include "third_party/lz4.h"

using namespace qvdp;

namespace {

// 1280x800 / 64px タイル = 20x13。最下段だけ高さ 32px（仕様の例と同じ）
constexpr int kWidth = 1280;
constexpr int kHeight = 800;
constexpr int kTileSize = 64;
constexpr int kTilesX = 20;
constexpr int kTilesY = 13;

ScreenConfig MakeConfig() {
    ScreenConfig config;
    config.width = kWidth;
    config.height = kHeight;
    config.tileSize = kTileSize;
    config.tilesX = kTilesX;
    config.tilesY = kTilesY;
    return config;
}

void AppendU16(std::vector<uint8_t>* out, uint16_t value) {
    out->push_back(static_cast<uint8_t>(value & 0xff));
    out->push_back(static_cast<uint8_t>(value >> 8));
}

void AppendU32(std::vector<uint8_t>* out, uint32_t value) {
    for (int i = 0; i < 4; ++i) {
        out->push_back(static_cast<uint8_t>((value >> (i * 8)) & 0xff));
    }
}

std::vector<uint8_t> MakeHeaderBytes(uint8_t type, uint8_t codec, uint32_t payloadLen, uint32_t screenId,
                                     uint16_t frameSeq) {
    std::vector<uint8_t> bytes;
    AppendU32(&bytes, kMagic);
    bytes.push_back(type);
    bytes.push_back(codec);
    AppendU16(&bytes, frameSeq);
    AppendU32(&bytes, payloadLen);
    AppendU32(&bytes, screenId);
    return bytes;
}

std::vector<uint8_t> MakeConfigPayload(uint16_t width, uint16_t height, uint16_t tileSize,
                                       uint16_t tilesX, uint16_t tilesY, uint16_t flags = 0) {
    std::vector<uint8_t> payload;
    AppendU16(&payload, width);
    AppendU16(&payload, height);
    AppendU16(&payload, tileSize);
    AppendU16(&payload, tilesX);
    AppendU16(&payload, tilesY);
    AppendU16(&payload, flags);
    return payload;
}

std::vector<uint8_t> MakeScreenListPayload(const std::vector<ScreenListEntry>& entries) {
    std::vector<uint8_t> payload;
    AppendU32(&payload, static_cast<uint32_t>(entries.size()));
    for (const ScreenListEntry& entry : entries) {
        AppendU32(&payload, entry.screenId);
        payload.push_back(static_cast<uint8_t>(entry.key.size()));
        payload.push_back(0);  // reserved
        payload.push_back(0);  // reserved
        payload.push_back(0);  // reserved
        payload.insert(payload.end(), entry.key.begin(), entry.key.end());
    }
    return payload;
}

// 中身が分かるダミーの BGRA タイル
std::vector<uint8_t> MakeTilePixels(int width, int height, uint8_t seed) {
    std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4);
    for (size_t i = 0; i < pixels.size(); ++i) {
        pixels[i] = static_cast<uint8_t>(seed + i * 7);
    }
    return pixels;
}

std::vector<uint8_t> Lz4Compress(const std::vector<uint8_t>& raw) {
    std::vector<uint8_t> compressed(static_cast<size_t>(LZ4_compressBound(static_cast<int>(raw.size()))));
    const int size = LZ4_compress_default(reinterpret_cast<const char*>(raw.data()),
                                          reinterpret_cast<char*>(compressed.data()),
                                          static_cast<int>(raw.size()), static_cast<int>(compressed.size()));
    assert(size > 0);
    compressed.resize(static_cast<size_t>(size));
    return compressed;
}

void AppendTileEntry(std::vector<uint8_t>* payload, uint16_t tileX, uint16_t tileY,
                     const std::vector<uint8_t>& data) {
    AppendU16(payload, tileX);
    AppendU16(payload, tileY);
    AppendU32(payload, static_cast<uint32_t>(data.size()));
    payload->insert(payload->end(), data.begin(), data.end());
}

struct RecordedTile {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    std::vector<uint8_t> bgra;
};

class RecordingSink : public TileSink {
public:
    void OnTile(int tileX, int tileY, int width, int height, const uint8_t* bgra, size_t bytes) override {
        RecordedTile tile;
        tile.x = tileX;
        tile.y = tileY;
        tile.width = width;
        tile.height = height;
        tile.bgra.assign(bgra, bgra + bytes);
        tiles.push_back(std::move(tile));
    }

    std::vector<RecordedTile> tiles;
};

std::vector<uint8_t> MakeScratch() {
    return std::vector<uint8_t>(static_cast<size_t>(kTileSize) * kTileSize * 4);
}

// 弾けたことだけでなく、想定した理由で弾けているかも確かめる
// （別の検証にたまたま引っかかって通ってしまうのを防ぐ）
void AssertRejected(bool ok, const std::string& error, const char* expected) {
    assert(!ok);
    if (error.find(expected) == std::string::npos) {
        std::printf("expected an error containing \"%s\" but got \"%s\"\n", expected, error.c_str());
        std::fflush(stdout);
    }
    assert(error.find(expected) != std::string::npos);
}

void TestPayloadReader() {
    const uint8_t data[8] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
    PayloadReader reader(data, sizeof(data));
    assert(reader.remaining() == 8);

    uint16_t u16 = 0;
    assert(reader.U16(&u16) && u16 == 0x0201);
    uint32_t u32 = 0;
    assert(reader.U32(&u32) && u32 == 0x06050403u);
    assert(reader.remaining() == 2);

    // 残り 2 バイトに 4 バイトは入らない。失敗しても位置は進まない
    assert(!reader.U32(&u32));
    assert(reader.remaining() == 2);
    const uint8_t* bytes = nullptr;
    assert(!reader.Bytes(3, &bytes));
    assert(reader.Bytes(2, &bytes) && bytes[0] == 0x07 && bytes[1] == 0x08);
    assert(reader.remaining() == 0);
    assert(!reader.U16(&u16));

    // 空でも壊れない
    PayloadReader empty(nullptr, 0);
    assert(empty.remaining() == 0);
    assert(!empty.U16(&u16));
}

void TestFnv1a() {
    // FNV-1a 32bit の既知の値。サーバー側と実装がずれたらここで気づける
    assert(Fnv1a(nullptr, 0) == 2166136261u);
    const char* text = "a";
    assert(Fnv1a(reinterpret_cast<const uint8_t*>(text), 1) == 0xe40c292cu);
    const char* foobar = "foobar";
    assert(Fnv1a(reinterpret_cast<const uint8_t*>(foobar), 6) == 0xbf9cf968u);
}

void TestHeader() {
    std::string error;
    PacketHeader header;

    const std::vector<uint8_t> good = MakeHeaderBytes(kTypeTileBatch, kCodecLz4, 1234, 0, 0x4321);
    assert(good.size() == kHeaderSize);
    assert(ParseHeader(good.data(), good.size(), &header, &error));
    assert(header.type == kTypeTileBatch);
    assert(header.codec == kCodecLz4);
    assert(header.frameSeq == 0x4321);
    assert(header.payloadLen == 1234);
    assert(header.screenId == 0);

    // 16 バイトに満たない
    AssertRejected(ParseHeader(good.data(), kHeaderSize - 1, &header, &error), error, "header is");

    // magic 不一致
    std::vector<uint8_t> broken = good;
    broken[0] = 'X';
    AssertRejected(ParseHeader(broken.data(), broken.size(), &header, &error), error, "bad magic");

    // payload_len が 32MiB 超え。ちょうど 32MiB は通す
    const std::vector<uint8_t> over = MakeHeaderBytes(kTypeTileBatch, kCodecRaw, kMaxPayload + 1, 0, 0);
    AssertRejected(ParseHeader(over.data(), over.size(), &header, &error), error, "payload_len");
    const std::vector<uint8_t> limit = MakeHeaderBytes(kTypeTileBatch, kCodecRaw, kMaxPayload, 0, 0);
    assert(ParseHeader(limit.data(), limit.size(), &header, &error));

    // 未知の codec
    const std::vector<uint8_t> codec = MakeHeaderBytes(kTypeTileBatch, 2, 0, 0, 0);
    AssertRejected(ParseHeader(codec.data(), codec.size(), &header, &error), error, "unknown codec");

    // screen_id は v1 では 0 のみ
    const std::vector<uint8_t> screen = MakeHeaderBytes(kTypeTileBatch, kCodecRaw, 0, 1, 0);
    AssertRejected(ParseHeader(screen.data(), screen.size(), &header, &error), error, "screen_id");

    // 未知の type はヘッダとしては妥当（呼び出し側が読み飛ばす）
    const std::vector<uint8_t> hevc = MakeHeaderBytes(kTypeHevcFrame, kCodecRaw, 16, 0, 0);
    assert(ParseHeader(hevc.data(), hevc.size(), &header, &error));
    assert(header.type == kTypeHevcFrame);
}

void TestConfig() {
    std::string error;
    ScreenConfig config;

    const std::vector<uint8_t> good = MakeConfigPayload(kWidth, kHeight, kTileSize, kTilesX, kTilesY);
    assert(good.size() == kConfigPayloadSize);
    assert(ParseConfig(good.data(), good.size(), 0, 0, &config, &error));
    assert(config == MakeConfig());
    assert(config.TileCount() == 260);
    // 端のタイルは切り詰められる。1280x800 では最下段だけ高さ 32px
    assert(config.TileWidth(0) == 64 && config.TileWidth(kTilesX - 1) == 64);
    assert(config.TileHeight(0) == 64 && config.TileHeight(kTilesY - 1) == 32);

    // payload 長が 12 バイトちょうどでない
    AssertRejected(ParseConfig(good.data(), good.size() - 1, 0, 0, &config, &error), error,
                   "config payload is");
    std::vector<uint8_t> longer = good;
    longer.push_back(0);
    AssertRejected(ParseConfig(longer.data(), longer.size(), 0, 0, &config, &error), error,
                   "config payload is");

    // tiles が width/height と tile_size から算出した値と食い違う
    const std::vector<uint8_t> badX = MakeConfigPayload(kWidth, kHeight, kTileSize, 19, kTilesY);
    AssertRejected(ParseConfig(badX.data(), badX.size(), 0, 0, &config, &error), error,
                   "config tiles 19x13");
    const std::vector<uint8_t> badY = MakeConfigPayload(kWidth, kHeight, kTileSize, kTilesX, 12);
    AssertRejected(ParseConfig(badY.data(), badY.size(), 0, 0, &config, &error), error,
                   "config tiles 20x12");
    // 切り上げなので 13（12.5 の切り上げ）が正しい。14 も弾く
    const std::vector<uint8_t> badY2 = MakeConfigPayload(kWidth, kHeight, kTileSize, kTilesX, 14);
    AssertRejected(ParseConfig(badY2.data(), badY2.size(), 0, 0, &config, &error), error,
                   "config tiles 20x14");

    // 0 サイズ
    const std::vector<uint8_t> zero = MakeConfigPayload(0, 0, kTileSize, 0, 0);
    AssertRejected(ParseConfig(zero.data(), zero.size(), 0, 0, &config, &error), error, "out of range");

    // tile_size が範囲外
    const std::vector<uint8_t> tiny = MakeConfigPayload(kWidth, kHeight, 4, 320, 200);
    AssertRejected(ParseConfig(tiny.data(), tiny.size(), 0, 0, &config, &error), error,
                   "tile_size 4 is out of range");
    const std::vector<uint8_t> huge = MakeConfigPayload(kWidth, kHeight, 512, 3, 2);
    AssertRejected(ParseConfig(huge.data(), huge.size(), 0, 0, &config, &error), error,
                   "tile_size 512 is out of range");

    // ランタイムの maxSwapchainImage を超える
    AssertRejected(ParseConfig(good.data(), good.size(), 1024, 1024, &config, &error), error,
                   "limit 1024x1024");
    assert(ParseConfig(good.data(), good.size(), 2048, 2048, &config, &error));

    // 総ピクセル数の上限（16M px）。8192x8192 は超える
    const std::vector<uint8_t> big = MakeConfigPayload(8192, 8192, 64, 128, 128);
    AssertRejected(ParseConfig(big.data(), big.size(), 0, 0, &config, &error), error, "pixel limit");

    // flags（bit0: サーバーが hevc_frame を送れる）を読み取る
    const std::vector<uint8_t> withFlags =
        MakeConfigPayload(kWidth, kHeight, kTileSize, kTilesX, kTilesY, kConfigFlagHevcCapable);
    assert(ParseConfig(withFlags.data(), withFlags.size(), 0, 0, &config, &error));
    assert(config.flags == kConfigFlagHevcCapable);

    // flags だけが違う config は画面構成の同一判定に含めない
    ScreenConfig withoutFlags = MakeConfig();
    assert(withoutFlags.flags == 0);
    assert(config == withoutFlags);
    assert(!(config != withoutFlags));
}

void TestTileBatchRoundTrip() {
    const ScreenConfig config = MakeConfig();
    std::vector<uint8_t> scratch = MakeScratch();
    std::string error;

    const std::vector<uint8_t> full = MakeTilePixels(64, 64, 3);
    const std::vector<uint8_t> edge = MakeTilePixels(64, 32, 91);

    // raw と lz4 を混ぜずに 1 パケットずつ確かめる（codec はヘッダで 1 つだけ決まるため）
    std::vector<uint8_t> payload;
    AppendU32(&payload, 2);
    AppendTileEntry(&payload, 0, 0, full);
    AppendTileEntry(&payload, 19, 12, edge);

    RecordingSink sink;
    uint32_t count = 0;
    assert(ParseTileBatch(payload.data(), payload.size(), kCodecRaw, config, scratch.data(),
                          scratch.size(), &sink, &count, &error));
    assert(count == 2);
    assert(sink.tiles.size() == 2);
    assert(sink.tiles[0].x == 0 && sink.tiles[0].y == 0);
    assert(sink.tiles[0].width == 64 && sink.tiles[0].height == 64);
    assert(sink.tiles[0].bgra == full);
    // 最下段は高さ 32px に切り詰められる
    assert(sink.tiles[1].x == 19 && sink.tiles[1].y == 12);
    assert(sink.tiles[1].width == 64 && sink.tiles[1].height == 32);
    assert(sink.tiles[1].bgra == edge);

    // LZ4 でも展開後が生バイト列と一致する
    std::vector<uint8_t> lz4Payload;
    AppendU32(&lz4Payload, 2);
    AppendTileEntry(&lz4Payload, 5, 7, Lz4Compress(full));
    AppendTileEntry(&lz4Payload, 0, 12, Lz4Compress(edge));

    RecordingSink lz4Sink;
    assert(ParseTileBatch(lz4Payload.data(), lz4Payload.size(), kCodecLz4, config, scratch.data(),
                          scratch.size(), &lz4Sink, &count, &error));
    assert(count == 2);
    assert(lz4Sink.tiles.size() == 2);
    assert(lz4Sink.tiles[0].bgra == full);
    assert(lz4Sink.tiles[1].bgra == edge);
    // ハッシュは展開後の生バイト列に対して取る
    assert(Fnv1a(lz4Sink.tiles[0].bgra.data(), lz4Sink.tiles[0].bgra.size()) ==
           Fnv1a(full.data(), full.size()));

    // タイル 0 個の batch も形としては妥当
    std::vector<uint8_t> empty;
    AppendU32(&empty, 0);
    RecordingSink emptySink;
    assert(ParseTileBatch(empty.data(), empty.size(), kCodecRaw, config, scratch.data(), scratch.size(),
                          &emptySink, &count, &error));
    assert(count == 0 && emptySink.tiles.empty());
}

void TestTileBatchRejectsBadInput() {
    const ScreenConfig config = MakeConfig();
    std::vector<uint8_t> scratch = MakeScratch();
    std::string error;
    uint32_t count = 0;
    RecordingSink sink;

    const std::vector<uint8_t> full = MakeTilePixels(64, 64, 11);

    std::vector<uint8_t> base;
    AppendU32(&base, 1);
    AppendTileEntry(&base, 3, 4, full);
    assert(ParseTileBatch(base.data(), base.size(), kCodecRaw, config, scratch.data(), scratch.size(),
                          &sink, &count, &error));

    // payload が tile_count にも足りない
    AssertRejected(ParseTileBatch(base.data(), 3, kCodecRaw, config, scratch.data(), scratch.size(),
                                  &sink, &count, &error),
                   error, "expected at least 4");

    // tile_count の水増し。1 タイル最小 9 バイトで上限を与えるので、確保する前に弾く
    std::vector<uint8_t> inflated = base;
    inflated[0] = 0xff;
    inflated[1] = 0xff;
    inflated[2] = 0xff;
    inflated[3] = 0xff;
    AssertRejected(ParseTileBatch(inflated.data(), inflated.size(), kCodecRaw, config, scratch.data(),
                                  scratch.size(), &sink, &count, &error),
                   error, "does not fit in");

    // 上限チェックは通るが、2 枚目のエントリが途中で切れている
    std::vector<uint8_t> shortCount = base;
    shortCount[0] = 2;
    // 8 バイトのエントリヘッダに満たない端切れを足す（1 枚目が大きいので tile_count の上限は通る）
    shortCount.resize(shortCount.size() + 5, 0);
    AssertRejected(ParseTileBatch(shortCount.data(), shortCount.size(), kCodecRaw, config,
                                  scratch.data(), scratch.size(), &sink, &count, &error),
                   error, "entry 1");

    // tile_x / tile_y が範囲外
    std::vector<uint8_t> badX = base;
    badX[4] = kTilesX;  // tile_x = 20
    badX[5] = 0;
    AssertRejected(ParseTileBatch(badX.data(), badX.size(), kCodecRaw, config, scratch.data(),
                                  scratch.size(), &sink, &count, &error),
                   error, "tile (20, 4) is outside");
    std::vector<uint8_t> badY = base;
    badY[6] = kTilesY;  // tile_y = 13
    badY[7] = 0;
    AssertRejected(ParseTileBatch(badY.data(), badY.size(), kCodecRaw, config, scratch.data(),
                                  scratch.size(), &sink, &count, &error),
                   error, "tile (3, 13) is outside");
    std::vector<uint8_t> hugeX = base;
    hugeX[4] = 0xff;
    hugeX[5] = 0xff;
    AssertRejected(ParseTileBatch(hugeX.data(), hugeX.size(), kCodecRaw, config, scratch.data(),
                                  scratch.size(), &sink, &count, &error),
                   error, "tile (65535, 4) is outside");

    // data_len = 0
    std::vector<uint8_t> zeroLen;
    AppendU32(&zeroLen, 1);
    AppendTileEntry(&zeroLen, 0, 0, {});
    zeroLen.resize(zeroLen.size() + 8, 0);  // 長さで弾かれないよう余白を足す
    AssertRejected(ParseTileBatch(zeroLen.data(), zeroLen.size(), kCodecRaw, config, scratch.data(),
                                  scratch.size(), &sink, &count, &error),
                   error, "data_len 0");

    // data_len が payload の残りを超える
    std::vector<uint8_t> overLen = base;
    overLen[8] = 0xff;
    overLen[9] = 0xff;
    overLen[10] = 0xff;
    overLen[11] = 0x00;
    AssertRejected(ParseTileBatch(overLen.data(), overLen.size(), kCodecRaw, config, scratch.data(),
                                  scratch.size(), &sink, &count, &error),
                   error, "does not fit in the payload");

    // raw なのに生バイト数と違う
    std::vector<uint8_t> shortRaw;
    AppendU32(&shortRaw, 1);
    AppendTileEntry(&shortRaw, 0, 0, MakeTilePixels(64, 63, 5));
    AssertRejected(ParseTileBatch(shortRaw.data(), shortRaw.size(), kCodecRaw, config, scratch.data(),
                                  scratch.size(), &sink, &count, &error),
                   error, "raw tile (0, 0) is 16128 bytes (expected 16384)");

    // LZ4 の展開後サイズが生バイト数と一致しない（64x64 のはずが 64x63 ぶん）
    std::vector<uint8_t> shortLz4;
    AppendU32(&shortLz4, 1);
    AppendTileEntry(&shortLz4, 0, 0, Lz4Compress(MakeTilePixels(64, 63, 5)));
    AssertRejected(ParseTileBatch(shortLz4.data(), shortLz4.size(), kCodecLz4, config, scratch.data(),
                                  scratch.size(), &sink, &count, &error),
                   error, "decompressed to 16128 bytes (expected 16384)");

    // 展開後が大きすぎる場合も、展開先の容量が生バイト数ちょうどなので失敗する
    std::vector<uint8_t> longLz4;
    AppendU32(&longLz4, 1);
    AppendTileEntry(&longLz4, 0, 12, Lz4Compress(MakeTilePixels(64, 64, 5)));  // 最下段は 32px
    AssertRejected(ParseTileBatch(longLz4.data(), longLz4.size(), kCodecLz4, config, scratch.data(),
                                  scratch.size(), &sink, &count, &error),
                   error, "lz4 tile (0, 12)");

    // LZ4 として壊れているデータ
    std::vector<uint8_t> garbage(64, 0xcd);
    std::vector<uint8_t> brokenLz4;
    AppendU32(&brokenLz4, 1);
    AppendTileEntry(&brokenLz4, 0, 0, garbage);
    AssertRejected(ParseTileBatch(brokenLz4.data(), brokenLz4.size(), kCodecLz4, config, scratch.data(),
                                  scratch.size(), &sink, &count, &error),
                   error, "lz4 tile (0, 0)");

    // 末尾に余りがある
    std::vector<uint8_t> trailing = base;
    trailing.push_back(0);
    AssertRejected(ParseTileBatch(trailing.data(), trailing.size(), kCodecRaw, config, scratch.data(),
                                  scratch.size(), &sink, &count, &error),
                   error, "trailing bytes");

    // 展開先バッファが足りないときは 1 バイトも書かずに弾く
    AssertRejected(ParseTileBatch(base.data(), base.size(), kCodecLz4, config, scratch.data(), 16, &sink,
                                  &count, &error),
                   error, "scratch buffer is too small");
}

void TestTileHashes() {
    std::string error;
    const size_t tileCount = MakeConfig().TileCount();

    std::vector<uint8_t> payload;
    AppendU32(&payload, static_cast<uint32_t>(tileCount));
    for (size_t i = 0; i < tileCount; ++i) {
        AppendU32(&payload, static_cast<uint32_t>(i) * 2654435761u);
    }

    std::vector<uint32_t> hashes;
    assert(ParseTileHashes(payload.data(), payload.size(), tileCount, &hashes, &error));
    assert(hashes.size() == tileCount);
    for (size_t i = 0; i < tileCount; ++i) {
        assert(hashes[i] == static_cast<uint32_t>(i) * 2654435761u);
    }

    // 長さが count と合わない
    AssertRejected(ParseTileHashes(payload.data(), payload.size() - 1, tileCount, &hashes, &error), error,
                   "tile_hashes payload is");
    // count がタイル総数と違う
    std::vector<uint8_t> badCount = payload;
    badCount[0] = 0;
    badCount[1] = 0;
    AssertRejected(ParseTileHashes(badCount.data(), badCount.size(), tileCount, &hashes, &error), error,
                   "does not match the 260 tile grid");
    // payload が短すぎる
    AssertRejected(ParseTileHashes(payload.data(), 3, tileCount, &hashes, &error), error,
                   "tile_hashes payload is");
}

void TestBuildResendReq() {
    std::vector<uint8_t> packet;
    std::string error;
    PacketHeader header;

    // count=0 は全画面再送
    BuildResendReq({}, kTilesX, &packet);
    assert(packet.size() == kHeaderSize + 4);
    assert(ParseHeader(packet.data(), packet.size(), &header, &error));
    assert(header.type == kTypeResendReq);
    assert(header.codec == kCodecRaw);
    assert(header.screenId == 0);
    assert(header.payloadLen == 4);
    assert(GetU32(packet.data() + kHeaderSize) == 0);

    // タイル番号（行優先）から tile_x / tile_y に展開する
    const std::vector<uint32_t> tiles = {0, 19, 20, 12 * kTilesX + 19};
    BuildResendReq(tiles, kTilesX, &packet);
    assert(ParseHeader(packet.data(), packet.size(), &header, &error));
    assert(header.payloadLen == 4 + tiles.size() * 4);
    assert(packet.size() == kHeaderSize + header.payloadLen);
    assert(GetU32(packet.data() + kHeaderSize) == tiles.size());
    const uint8_t* entries = packet.data() + kHeaderSize + 4;
    assert(GetU16(entries + 0) == 0 && GetU16(entries + 2) == 0);
    assert(GetU16(entries + 4) == 19 && GetU16(entries + 6) == 0);
    assert(GetU16(entries + 8) == 0 && GetU16(entries + 10) == 1);
    assert(GetU16(entries + 12) == 19 && GetU16(entries + 14) == 12);
}

void TestPingPong() {
    std::string error;
    uint64_t serverTime = 0;

    // payload はリトルエンディアンの u64。上位 32bit まで取りこぼさない
    const uint64_t sent = 0x0123456789abcdefull;
    std::vector<uint8_t> payload;
    AppendU32(&payload, static_cast<uint32_t>(sent & 0xffffffffu));
    AppendU32(&payload, static_cast<uint32_t>(sent >> 32));
    assert(payload.size() == kPingPayloadSize);
    assert(ParsePing(payload.data(), payload.size(), kCodecRaw, &serverTime, &error));
    assert(serverTime == sent);

    // pong はヘッダとして妥当で、ping の payload をバイト単位でそのまま返す
    std::vector<uint8_t> packet;
    BuildPong(serverTime, &packet);
    assert(packet.size() == kHeaderSize + kPingPayloadSize);
    PacketHeader header;
    assert(ParseHeader(packet.data(), packet.size(), &header, &error));
    assert(header.type == kTypePong);
    assert(header.codec == kCodecRaw);
    assert(header.frameSeq == 0);
    assert(header.payloadLen == kPingPayloadSize);
    assert(header.screenId == 0);
    assert(std::memcmp(packet.data() + kHeaderSize, payload.data(), kPingPayloadSize) == 0);
    assert(GetU64(packet.data() + kHeaderSize) == sent);

    // payload_len は常に 8。短くても長くても弾き、出力は書き換えない
    serverTime = 42;
    AssertRejected(ParsePing(payload.data(), kPingPayloadSize - 1, kCodecRaw, &serverTime, &error), error,
                   "ping payload is 7 bytes (expected 8)");
    std::vector<uint8_t> longer = payload;
    longer.push_back(0);
    AssertRejected(ParsePing(longer.data(), longer.size(), kCodecRaw, &serverTime, &error), error,
                   "ping payload is 9 bytes (expected 8)");
    AssertRejected(ParsePing(nullptr, 0, kCodecRaw, &serverTime, &error), error, "ping payload is 0 bytes");
    // codec は常に raw。長さが正しくても lz4 なら弾く
    AssertRejected(ParsePing(payload.data(), payload.size(), kCodecLz4, &serverTime, &error), error,
                   "ping codec 1 is not raw");
    assert(serverTime == 42);

    // ping ヘッダ自体も通常の検証を通る
    const std::vector<uint8_t> pingHeader = MakeHeaderBytes(kTypePing, kCodecRaw, 8, 0, 0);
    assert(ParseHeader(pingHeader.data(), pingHeader.size(), &header, &error));
    assert(header.type == kTypePing && header.payloadLen == kPingPayloadSize);
}

void TestBatchAck() {
    std::string error;
    std::vector<uint8_t> packet;

    // frame_seq は u16 のまま、リトルエンディアンで返す。reserved は 0
    BuildBatchAck(0xabcd, &packet);
    assert(packet.size() == kHeaderSize + kBatchAckPayloadSize);
    PacketHeader header;
    assert(ParseHeader(packet.data(), packet.size(), &header, &error));
    assert(header.type == kTypeBatchAck);
    assert(header.codec == kCodecRaw);
    assert(header.frameSeq == 0);
    assert(header.payloadLen == kBatchAckPayloadSize);
    assert(header.screenId == 0);
    assert(packet[kHeaderSize] == 0xcd && packet[kHeaderSize + 1] == 0xab);
    assert(GetU16(packet.data() + kHeaderSize) == 0xabcd);
    assert(GetU16(packet.data() + kHeaderSize + 2) == 0);

    // ラップ前後の値もそのまま載る
    BuildBatchAck(0xffff, &packet);
    assert(GetU16(packet.data() + kHeaderSize) == 0xffff);
    BuildBatchAck(0, &packet);
    assert(GetU16(packet.data() + kHeaderSize) == 0);
    assert(packet.size() == kHeaderSize + kBatchAckPayloadSize);

    // 前に大きなパケット（pong より長い）を組み立てたバッファを使い回しても、長さと中身は作り直す
    std::vector<uint8_t> reused(64, 0xee);
    BuildBatchAck(7, &reused);
    assert(reused.size() == kHeaderSize + kBatchAckPayloadSize);
    assert(ParseHeader(reused.data(), reused.size(), &header, &error));
    assert(header.type == kTypeBatchAck && header.payloadLen == kBatchAckPayloadSize);
    assert(GetU16(reused.data() + kHeaderSize) == 7);
    assert(GetU16(reused.data() + kHeaderSize + 2) == 0);
}

std::vector<uint8_t> MakeHevcFramePayload(uint8_t videoCodec, uint8_t flags, uint16_t width,
                                          uint16_t height, const std::vector<uint8_t>& data) {
    std::vector<uint8_t> payload;
    payload.push_back(videoCodec);
    payload.push_back(flags);
    AppendU16(&payload, 0);  // reserved
    AppendU16(&payload, width);
    AppendU16(&payload, height);
    payload.insert(payload.end(), data.begin(), data.end());
    return payload;
}

void TestHevcFrame() {
    std::string error;
    const ScreenConfig config = MakeConfig();
    PacketHeader header;
    header.type = kTypeHevcFrame;
    header.codec = kCodecRaw;

    const std::vector<uint8_t> data = {0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0c, 0xab};
    const std::vector<uint8_t> idrPayload =
        MakeHevcFramePayload(kVideoCodecHevc, kHevcFrameFlagIdr,
                             static_cast<uint16_t>(config.width), static_cast<uint16_t>(config.height), data);

    HevcFrame frame;
    assert(ParseHevcFrame(header, idrPayload.data(), idrPayload.size(), config, &frame, &error));
    assert(frame.isIdr);
    assert(frame.dataLen == data.size());
    assert(std::memcmp(frame.data, data.data(), data.size()) == 0);

    // flags のbit0 が立っていなければ IDR ではない
    const std::vector<uint8_t> nonIdrPayload = MakeHevcFramePayload(
        kVideoCodecHevc, 0, static_cast<uint16_t>(config.width), static_cast<uint16_t>(config.height), data);
    assert(ParseHevcFrame(header, nonIdrPayload.data(), nonIdrPayload.size(), config, &frame, &error));
    assert(!frame.isIdr);

    // ヘッダの codec が raw 以外なら拒否
    PacketHeader lz4Header = header;
    lz4Header.codec = kCodecLz4;
    AssertRejected(
        ParseHevcFrame(lz4Header, idrPayload.data(), idrPayload.size(), config, &frame, &error), error,
        "hevc_frame codec 1 is not raw");

    // payload が 8 バイト未満（固定部に届かない）
    AssertRejected(ParseHevcFrame(header, idrPayload.data(), 7, config, &frame, &error), error,
                   "expected at least 8");

    // video_codec が 1 以外
    std::vector<uint8_t> badCodec = idrPayload;
    badCodec[0] = 0;
    AssertRejected(ParseHevcFrame(header, badCodec.data(), badCodec.size(), config, &frame, &error), error,
                   "video_codec 0 is not supported");

    // width が config と不一致
    std::vector<uint8_t> badWidth = idrPayload;
    badWidth[4] = static_cast<uint8_t>((config.width + 1) & 0xff);
    badWidth[5] = static_cast<uint8_t>((config.width + 1) >> 8);
    AssertRejected(ParseHevcFrame(header, badWidth.data(), badWidth.size(), config, &frame, &error), error,
                   "does not match config");

    // height が config と不一致
    std::vector<uint8_t> badHeight = idrPayload;
    badHeight[6] = static_cast<uint8_t>((config.height + 1) & 0xff);
    badHeight[7] = static_cast<uint8_t>((config.height + 1) >> 8);
    AssertRejected(ParseHevcFrame(header, badHeight.data(), badHeight.size(), config, &frame, &error),
                   error, "does not match config");

    // data が 0 バイト（payload がちょうど 8 バイト）
    const std::vector<uint8_t> noData =
        MakeHevcFramePayload(kVideoCodecHevc, kHevcFrameFlagIdr, static_cast<uint16_t>(config.width),
                             static_cast<uint16_t>(config.height), {});
    assert(noData.size() == kHevcFrameHeaderSize);
    AssertRejected(ParseHevcFrame(header, noData.data(), noData.size(), config, &frame, &error), error,
                   "0 bytes of data");
}

void TestScreenList() {
    std::string error;
    std::vector<ScreenListEntry> entries(2);
    entries[0].screenId = 0;
    entries[0].key = {'m', 'a', 'i', 'n'};
    entries[1].screenId = 2;
    entries[1].key.assign(kMaxScreenKeyLen, 0xcd);  // 境界値 64

    const std::vector<uint8_t> payload = MakeScreenListPayload(entries);
    std::vector<ScreenListEntry> parsed;
    assert(ParseScreenList(payload.data(), payload.size(), kMaxScreens, &parsed, &error));
    assert(parsed.size() == 2);
    assert(parsed[0].screenId == 0 && parsed[0].key == entries[0].key);
    assert(parsed[1].screenId == 2 && parsed[1].key == entries[1].key);

    // count はクライアントが申告した最大画面数以下。maxScreens=1 なら count=2 は超過
    AssertRejected(ParseScreenList(payload.data(), payload.size(), 1, &parsed, &error), error,
                   "count 2 exceeds");

    // count は kMaxScreens(3) 以下。maxScreens に大きい値を渡しても 3 でクランプされる
    std::vector<ScreenListEntry> four(4);
    for (uint32_t i = 0; i < 4; ++i) {
        four[i].screenId = i;
    }
    const std::vector<uint8_t> tooMany = MakeScreenListPayload(four);
    AssertRejected(ParseScreenList(tooMany.data(), tooMany.size(), 10, &parsed, &error), error,
                   "exceeds the max 3");

    // key_len が 64 を超える
    std::vector<ScreenListEntry> bigKey(1);
    bigKey[0].key.assign(kMaxScreenKeyLen + 1, 0);
    const std::vector<uint8_t> badKey = MakeScreenListPayload(bigKey);
    AssertRejected(ParseScreenList(badKey.data(), badKey.size(), kMaxScreens, &parsed, &error), error,
                   "key_len 65 exceeds");

    // 末尾のエントリの key が途中で切れている
    std::vector<uint8_t> truncated = payload;
    truncated.pop_back();
    AssertRejected(ParseScreenList(truncated.data(), truncated.size(), kMaxScreens, &parsed, &error),
                   error, "does not fit");

    // 末尾に余りがある
    std::vector<uint8_t> trailing = payload;
    trailing.push_back(0);
    AssertRejected(ParseScreenList(trailing.data(), trailing.size(), kMaxScreens, &parsed, &error), error,
                   "trailing bytes");

    // count（先頭の u32）すら読めない
    AssertRejected(ParseScreenList(payload.data(), 3, kMaxScreens, &parsed, &error), error,
                   "expected at least 4");

    // count=0（画面なし）でも形として成り立つ
    const std::vector<uint8_t> empty = MakeScreenListPayload({});
    assert(ParseScreenList(empty.data(), empty.size(), kMaxScreens, &parsed, &error));
    assert(parsed.empty());
}

void TestBuildClientCapsMultiScreen() {
    std::vector<uint8_t> packet;

    BuildClientCaps(kClientCapsHevcDecode, 3, &packet);
    assert(packet.size() == kHeaderSize + kClientCapsPayloadSize);
    uint32_t flags = GetU32(packet.data() + kHeaderSize);
    assert((flags & kClientCapsHevcDecode) != 0);
    assert((flags & kClientCapsMultiScreen) != 0);
    assert(ClientCapsMaxScreens(flags) == 3);

    // maxScreens<=0 は複数画面非対応として送る（bit1 を立てない）
    BuildClientCaps(kClientCapsHevcDecode, 0, &packet);
    flags = GetU32(packet.data() + kHeaderSize);
    assert((flags & kClientCapsMultiScreen) == 0);
    assert(flags == kClientCapsHevcDecode);

    // 255 を超えるぶんは切り詰める
    BuildClientCaps(0, 1000, &packet);
    flags = GetU32(packet.data() + kHeaderSize);
    assert(ClientCapsMaxScreens(flags) == 255);
}

void TestBuildClientCapsAndKeyframeReq() {
    std::string error;
    std::vector<uint8_t> packet;
    PacketHeader header;

    BuildClientCaps(kClientCapsHevcDecode, &packet);
    assert(packet.size() == kHeaderSize + kClientCapsPayloadSize);
    assert(ParseHeader(packet.data(), packet.size(), &header, &error));
    assert(header.type == kTypeClientCaps);
    assert(header.codec == kCodecRaw);
    assert(header.frameSeq == 0);
    assert(header.payloadLen == kClientCapsPayloadSize);
    assert(header.screenId == 0);
    assert(GetU32(packet.data() + kHeaderSize) == kClientCapsHevcDecode);

    BuildClientCaps(0, &packet);
    assert(GetU32(packet.data() + kHeaderSize) == 0);

    BuildKeyframeReq(&packet);
    assert(packet.size() == kHeaderSize);
    assert(ParseHeader(packet.data(), packet.size(), &header, &error));
    assert(header.type == kTypeKeyframeReq);
    assert(header.codec == kCodecRaw);
    assert(header.frameSeq == 0);
    assert(header.payloadLen == 0);
    assert(header.screenId == 0);
}

}  // namespace

int main() {
    TestPayloadReader();
    TestFnv1a();
    TestHeader();
    TestConfig();
    TestTileBatchRoundTrip();
    TestTileBatchRejectsBadInput();
    TestTileHashes();
    TestBuildResendReq();
    TestPingPong();
    TestBatchAck();
    TestHevcFrame();
    TestScreenList();
    TestBuildClientCapsMultiScreen();
    TestBuildClientCapsAndKeyframeReq();
    std::printf("test_net_protocol: ok\n");
    return 0;
}
