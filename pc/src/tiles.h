#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "protocol.h"

// 画面を 64×64 のタイルに分割する。端のタイルは切り詰める（docs/protocol.md）

namespace qvdp {

struct TileGrid {
    int width = 0;
    int height = 0;
    int tileSize = kTileSize;
    int tilesX = 0;
    int tilesY = 0;

    int TileCount() const { return tilesX * tilesY; }

    // 端のタイルは画面からはみ出す分を切り詰める
    int TileWidth(int tx) const {
        assert(tx >= 0 && tx < tilesX);
        const int rest = width - tx * tileSize;
        return rest < tileSize ? rest : tileSize;
    }
    int TileHeight(int ty) const {
        assert(ty >= 0 && ty < tilesY);
        const int rest = height - ty * tileSize;
        return rest < tileSize ? rest : tileSize;
    }
    // BGRA8 の生バイト数
    size_t TileBytes(int tx, int ty) const {
        return static_cast<size_t>(TileWidth(tx)) * static_cast<size_t>(TileHeight(ty)) * 4;
    }
};

TileGrid MakeTileGrid(int width, int height, int tileSize = kTileSize);

// FNV-1a 32bit。Quest 側と同じ実装を使うこと
constexpr uint32_t kFnvOffsetBasis = 2166136261u;
constexpr uint32_t kFnvPrime = 16777619u;

// 途中から続けて回す。タイルを組み立てずに行ごとハッシュするために使う
inline uint32_t Fnv1a32Update(uint32_t hash, const uint8_t* data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        hash ^= data[i];
        hash *= kFnvPrime;
    }
    return hash;
}

inline uint32_t Fnv1a32(const uint8_t* data, size_t len) {
    return Fnv1a32Update(kFnvOffsetBasis, data, len);
}

// frame（BGRA8、width*height*4）からタイルを行ごとに抜き出して out に詰める
void CopyTile(const std::vector<uint8_t>& frame, const TileGrid& grid, int tx, int ty,
              std::vector<uint8_t>* out);

// 行ピッチ srcPitch の BGRA8 画像から、行末の余りを詰めて out（width*height*4）に写す。
// D3D11 の Map で得る RowPitch は width*4 より大きいことがある。
// srcPitch が width*4 より小さい、または width/height が 0 以下なら何もせず false
bool PackBgraRows(const uint8_t* src, size_t srcPitch, int width, int height,
                  std::vector<uint8_t>* out);

// 全タイルのハッシュを行優先で計算する
void HashAllTiles(const std::vector<uint8_t>& frame, const TileGrid& grid,
                  std::vector<uint32_t>* hashes);

// 送るタイルを決める。
//
// - keyframe か resendAll なら全タイル
// - それ以外は previousHashes と違うタイル。previousHashes の要素数が合わなければ全タイル
// - resendTiles は変化の有無にかかわらず加える（範囲外のインデックスは捨てる）
//
// tiles は行優先で重複なし。changedCount には「画面が変わったタイル数」だけを入れる
// （再送要求ぶんは含めない。送信停止の判定と統計に使う）
void CollectTiles(const TileGrid& grid, const std::vector<uint32_t>& hashes,
                  const std::vector<uint32_t>& previousHashes, bool keyframe,
                  const std::vector<TileIndex>& resendTiles, bool resendAll,
                  std::vector<uint8_t>* marks, std::vector<TileIndex>* tiles,
                  size_t* changedCount);

}  // namespace qvdp
