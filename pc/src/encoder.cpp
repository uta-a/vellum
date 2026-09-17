#include "encoder.h"

#include <cstdio>

#include "third_party/lz4/lz4.h"

namespace qvdp {
namespace {

// 高速モードの acceleration。1 は LZ4_compress_default と同じ。
// 大きくすると速くなるかわりに縮まない。実測で調整する前提の既定値
constexpr int kLz4Acceleration = 1;

// tiles を payload 上限で切って tile_batch にする
void AppendBatches(const std::vector<TilePayload>& tiles, uint8_t codec, uint16_t frameSeq,
                   size_t maxPayloadLen, std::vector<std::vector<uint8_t>>* packets,
                   EncodeStats* stats) {
    size_t begin = 0;
    while (begin < tiles.size()) {
        size_t payloadLen = 4;  // tile_count
        size_t end = begin;
        while (end < tiles.size()) {
            const size_t entry = 8 + tiles[end].data.size();
            if (payloadLen + entry > maxPayloadLen) {
                break;
            }
            payloadLen += entry;
            ++end;
        }
        if (end == begin) {
            // 1 タイルだけで上限を超える。64×64 のタイルでは起きないが、
            // 壊れたパケットを送るより捨てる
            std::fprintf(stderr, "dropping tile (%u, %u): %zu bytes exceeds the payload limit\n",
                         tiles[begin].index.x, tiles[begin].index.y, tiles[begin].data.size());
            ++stats->droppedTiles;
            ++begin;
            continue;
        }
        std::vector<uint8_t> packet =
            BuildTileBatch(tiles.data() + begin, end - begin, codec, frameSeq);
        stats->packetBytes += packet.size();
        packets->push_back(std::move(packet));
        begin = end;
    }
}

}  // namespace

std::vector<std::vector<uint8_t>> EncodeTileBatches(const std::vector<uint8_t>& frame,
                                                    const TileGrid& grid,
                                                    const std::vector<TileIndex>& tiles,
                                                    uint16_t frameSeq, EncodeStats* stats,
                                                    size_t maxPayloadLen) {
    std::vector<std::vector<uint8_t>> packets;
    if (tiles.empty()) {
        return packets;
    }

    std::vector<TilePayload> compressed;
    std::vector<TilePayload> rawTiles;
    compressed.reserve(tiles.size());

    std::vector<uint8_t> raw;
    std::vector<uint8_t> scratch;
    for (const TileIndex& index : tiles) {
        CopyTile(frame, grid, index.x, index.y, &raw);
        stats->rawBytes += raw.size();

        scratch.resize(static_cast<size_t>(LZ4_compressBound(static_cast<int>(raw.size()))));
        const int size = LZ4_compress_fast(reinterpret_cast<const char*>(raw.data()),
                                           reinterpret_cast<char*>(scratch.data()),
                                           static_cast<int>(raw.size()),
                                           static_cast<int>(scratch.size()), kLz4Acceleration);
        TilePayload tile;
        tile.index = index;
        if (size > 0 && static_cast<size_t>(size) < raw.size()) {
            tile.data.assign(scratch.begin(), scratch.begin() + size);
            stats->encodedTileBytes += tile.data.size();
            compressed.push_back(std::move(tile));
        } else {
            // 縮まなかったタイルは codec=raw の batch に回す
            tile.data = raw;
            stats->encodedTileBytes += tile.data.size();
            ++stats->rawTiles;
            rawTiles.push_back(std::move(tile));
        }
        ++stats->tileCount;
    }

    AppendBatches(compressed, kCodecLz4, frameSeq, maxPayloadLen, &packets, stats);
    AppendBatches(rawTiles, kCodecRaw, frameSeq, maxPayloadLen, &packets, stats);
    return packets;
}

}  // namespace qvdp
