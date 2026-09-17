// LZ4 の往復と、tile_batch を組み立て直したときに元のタイルへ戻ることを確認する
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <map>
#include <utility>
#include <vector>

#include "encoder.h"
#include "protocol.h"
#include "third_party/lz4/lz4.h"
#include "tiles.h"

using namespace qvdp;

namespace {

// 再現できる疑似乱数（圧縮できないデータを作るため）
struct Lcg {
    uint32_t state = 12345u;
    uint8_t Next() {
        state = state * 1664525u + 1013904223u;
        return static_cast<uint8_t>(state >> 24);
    }
};

void TestLz4RoundTrip() {
    // よく縮むデータ
    std::vector<uint8_t> source(64 * 64 * 4, 0x20);
    for (size_t i = 0; i < source.size(); i += 64) {
        source[i] = 0x7f;
    }

    std::vector<char> compressed(static_cast<size_t>(LZ4_compressBound(
        static_cast<int>(source.size()))));
    const int size = LZ4_compress_fast(reinterpret_cast<const char*>(source.data()),
                                       compressed.data(), static_cast<int>(source.size()),
                                       static_cast<int>(compressed.size()), 1);
    assert(size > 0);
    assert(static_cast<size_t>(size) < source.size());

    std::vector<uint8_t> restored(source.size());
    const int decoded =
        LZ4_decompress_safe(compressed.data(), reinterpret_cast<char*>(restored.data()), size,
                            static_cast<int>(restored.size()));
    assert(decoded == static_cast<int>(source.size()));
    assert(restored == source);

    // 縮まないデータでも往復する
    Lcg lcg;
    std::vector<uint8_t> noise(64 * 32 * 4);
    for (uint8_t& byte : noise) {
        byte = lcg.Next();
    }
    std::vector<char> noiseCompressed(
        static_cast<size_t>(LZ4_compressBound(static_cast<int>(noise.size()))));
    const int noiseSize = LZ4_compress_fast(reinterpret_cast<const char*>(noise.data()),
                                            noiseCompressed.data(), static_cast<int>(noise.size()),
                                            static_cast<int>(noiseCompressed.size()), 1);
    assert(noiseSize > 0);
    std::vector<uint8_t> noiseRestored(noise.size());
    assert(LZ4_decompress_safe(noiseCompressed.data(),
                               reinterpret_cast<char*>(noiseRestored.data()), noiseSize,
                               static_cast<int>(noiseRestored.size())) ==
           static_cast<int>(noise.size()));
    assert(noiseRestored == noise);

    // 出力バッファが足りなければ失敗する（展開側の検証）
    std::vector<uint8_t> tooSmall(source.size() - 1);
    assert(LZ4_decompress_safe(compressed.data(), reinterpret_cast<char*>(tooSmall.data()), size,
                               static_cast<int>(tooSmall.size())) < 0);
}

// 左半分は単調なパターン（縮む）、右半分は乱数（縮まない）
std::vector<uint8_t> MakeFrame(const TileGrid& grid) {
    Lcg lcg;
    std::vector<uint8_t> frame(static_cast<size_t>(grid.width) * grid.height * 4);
    for (int y = 0; y < grid.height; ++y) {
        for (int x = 0; x < grid.width; ++x) {
            uint8_t* pixel = frame.data() + (static_cast<size_t>(y) * grid.width + x) * 4;
            if (x < grid.width / 2) {
                pixel[0] = static_cast<uint8_t>(y / 8);
                pixel[1] = 0x30;
                pixel[2] = 0x30;
            } else {
                pixel[0] = lcg.Next();
                pixel[1] = lcg.Next();
                pixel[2] = lcg.Next();
            }
            pixel[3] = 0xff;
        }
    }
    return frame;
}

void TestEncodeTileBatches() {
    const TileGrid grid = MakeTileGrid(1280, 800);
    const std::vector<uint8_t> frame = MakeFrame(grid);

    // 圧縮できるタイルとできないタイル、切り詰められた最下段を混ぜる
    std::vector<TileIndex> tiles;
    for (int tx = 0; tx < grid.tilesX; ++tx) {
        tiles.push_back({static_cast<uint16_t>(tx), 5});
        tiles.push_back({static_cast<uint16_t>(tx), 12});
    }

    EncodeStats stats;
    const std::vector<std::vector<uint8_t>> packets =
        EncodeTileBatches(frame, grid, tiles, 11, &stats);
    assert(!packets.empty());
    assert(stats.tileCount == tiles.size());
    assert(stats.rawTiles > 0);          // 右半分の乱数タイルは raw に回る
    assert(stats.rawTiles < tiles.size());  // 左半分は縮む
    assert(stats.encodedTileBytes < stats.rawBytes);

    size_t packetBytes = 0;
    std::map<std::pair<uint16_t, uint16_t>, std::vector<uint8_t>> received;
    for (const std::vector<uint8_t>& packet : packets) {
        packetBytes += packet.size();
        PacketHeader header;
        assert(ParseHeader(packet.data(), packet.size(), &header));
        assert(header.type == kTypeTileBatch);
        assert(header.frameSeq == 11);
        assert(header.payloadLen <= kMaxPayloadLen);
        assert(packet.size() == kHeaderSize + header.payloadLen);

        std::vector<TilePayload> parsed;
        assert(ParseTileBatch(packet.data() + kHeaderSize, header.payloadLen,
                              static_cast<uint16_t>(grid.tilesX),
                              static_cast<uint16_t>(grid.tilesY), &parsed));
        for (const TilePayload& tile : parsed) {
            const size_t rawSize = grid.TileBytes(tile.index.x, tile.index.y);
            std::vector<uint8_t> restored(rawSize);
            if (header.codec == kCodecLz4) {
                const int decoded = LZ4_decompress_safe(
                    reinterpret_cast<const char*>(tile.data.data()),
                    reinterpret_cast<char*>(restored.data()), static_cast<int>(tile.data.size()),
                    static_cast<int>(restored.size()));
                // 展開後は必ず生バイト数と一致する（docs/protocol.md）
                assert(decoded == static_cast<int>(rawSize));
            } else {
                assert(header.codec == kCodecRaw);
                assert(tile.data.size() == rawSize);
                restored = tile.data;
            }
            const auto key = std::make_pair(tile.index.x, tile.index.y);
            assert(received.find(key) == received.end());  // 同じタイルは 1 度だけ
            received.emplace(key, std::move(restored));
        }
    }
    assert(stats.packetBytes == packetBytes);
    assert(received.size() == tiles.size());

    // 展開したタイルが元の画面と一致する
    std::vector<uint8_t> expected;
    for (const TileIndex& index : tiles) {
        CopyTile(frame, grid, index.x, index.y, &expected);
        assert(received[std::make_pair(index.x, index.y)] == expected);
    }

    // 空のタイル一覧ならパケットは作らない
    EncodeStats emptyStats;
    assert(EncodeTileBatches(frame, grid, {}, 0, &emptyStats).empty());
    assert(emptyStats.tileCount == 0);
}

// payload 上限での分割。上限を下げて、32MiB と同じ経路を通す
void TestBatchSplitting() {
    const TileGrid grid = MakeTileGrid(1280, 800);
    const std::vector<uint8_t> frame = MakeFrame(grid);

    std::vector<TileIndex> tiles;
    for (int ty = 0; ty < grid.tilesY; ++ty) {
        for (int tx = 0; tx < grid.tilesX; ++tx) {
            tiles.push_back({static_cast<uint16_t>(tx), static_cast<uint16_t>(ty)});
        }
    }

    const size_t limit = 64 * 1024;  // 1 タイル（最大 16KiB + 8）より大きく、全体よりは小さい
    EncodeStats stats;
    const std::vector<std::vector<uint8_t>> packets =
        EncodeTileBatches(frame, grid, tiles, 3, &stats, limit);
    assert(packets.size() > 2);  // 分割されている
    assert(stats.droppedTiles == 0);

    std::map<std::pair<uint16_t, uint16_t>, std::vector<uint8_t>> received;
    for (const std::vector<uint8_t>& packet : packets) {
        PacketHeader header;
        assert(ParseHeader(packet.data(), packet.size(), &header));
        assert(header.payloadLen <= limit);
        std::vector<TilePayload> parsed;
        assert(ParseTileBatch(packet.data() + kHeaderSize, header.payloadLen,
                              static_cast<uint16_t>(grid.tilesX),
                              static_cast<uint16_t>(grid.tilesY), &parsed));
        assert(!parsed.empty());
        for (const TilePayload& tile : parsed) {
            const size_t rawSize = grid.TileBytes(tile.index.x, tile.index.y);
            std::vector<uint8_t> restored(rawSize);
            if (header.codec == kCodecLz4) {
                assert(LZ4_decompress_safe(reinterpret_cast<const char*>(tile.data.data()),
                                           reinterpret_cast<char*>(restored.data()),
                                           static_cast<int>(tile.data.size()),
                                           static_cast<int>(restored.size())) ==
                       static_cast<int>(rawSize));
            } else {
                restored = tile.data;
            }
            const auto key = std::make_pair(tile.index.x, tile.index.y);
            assert(received.find(key) == received.end());
            received.emplace(key, std::move(restored));
        }
    }
    // 全タイルがちょうど 1 度ずつ復元できる
    assert(received.size() == tiles.size());
    std::vector<uint8_t> expected;
    for (const TileIndex& index : tiles) {
        CopyTile(frame, grid, index.x, index.y, &expected);
        assert(received[std::make_pair(index.x, index.y)] == expected);
    }

    // 1 タイルだけで上限を超えるときは、壊れたパケットを送らずに捨てる
    EncodeStats tinyStats;
    const std::vector<std::vector<uint8_t>> none =
        EncodeTileBatches(frame, grid, tiles, 4, &tinyStats, 64);
    assert(none.empty());
    assert(tinyStats.droppedTiles == tiles.size());
}

}  // namespace

int main() {
    TestLz4RoundTrip();
    TestEncodeTileBatches();
    TestBatchSplitting();
    std::printf("test_encoder: ok\n");
    return 0;
}
