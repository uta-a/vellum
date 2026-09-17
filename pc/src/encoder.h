#pragma once

#include <cstdint>
#include <vector>

#include "protocol.h"
#include "tiles.h"

// 変化したタイルを tile_batch パケットの列にする。

namespace qvdp {

struct EncodeStats {
    size_t tileCount = 0;         // 処理したタイル数（droppedTiles を含む）
    size_t rawBytes = 0;          // 圧縮前のタイル生バイト数
    size_t encodedTileBytes = 0;  // 圧縮後のタイルデータ（ヘッダとタイル見出しを除く）
    size_t packetBytes = 0;       // 実際に送るバイト数（ヘッダ込み）
    size_t rawTiles = 0;          // 圧縮で小さくならず codec=raw に回したタイル数
    size_t droppedTiles = 0;      // 単独で payload 上限を超えて捨てたタイル数
};

// frame（BGRA8）から tiles のタイルを取り出し、LZ4 高速モードで圧縮して tile_batch を作る。
//
// codec はヘッダ単位なので（docs/protocol.md）、圧縮が効かないタイルは
// codec=raw の別 batch にまとめる。1 パケットの payload は maxPayloadLen を超えないよう分割する。
// maxPayloadLen は分割のテスト用に下げられるようにしてあり、既定は仕様どおりの 32MiB。
std::vector<std::vector<uint8_t>> EncodeTileBatches(const std::vector<uint8_t>& frame,
                                                    const TileGrid& grid,
                                                    const std::vector<TileIndex>& tiles,
                                                    uint16_t frameSeq, EncodeStats* stats,
                                                    size_t maxPayloadLen = kMaxPayloadLen);

}  // namespace qvdp
