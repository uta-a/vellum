#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "protocol.h"

// 画面を 64×64 のタイルに分割する。端のタイルは切り詰める（docs/protocol.md）。
// 差分検出（前フレームとの memcmp、キャプチャの変化領域からの候補タイル）もここに置く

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

// 画素単位の矩形。キャプチャの変化領域（DirtyRegions）と、部分的な読み戻しの範囲に使う
struct PixelRect {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
};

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

// 行ピッチ srcPitch の BGRA8 画像（width*height）から rect の範囲だけを frame（width*height*4、
// 行の余りなし）の同じ位置に写す。部分的な読み戻しで、変化した範囲だけを更新するのに使う。
// rect が画面をはみ出す・空、srcPitch が width*4 より小さい、frame の大きさが合わないときは
// 何もせず false
bool CopyBgraRect(const uint8_t* src, size_t srcPitch, int width, int height,
                  const PixelRect& rect, std::vector<uint8_t>* frame);

// 全タイルのハッシュを行優先で計算する
void HashAllTiles(const std::vector<uint8_t>& frame, const TileGrid& grid,
                  std::vector<uint32_t>* hashes);

// marks（行優先、タイル数ぶん）が 1 のタイルだけハッシュを計算し直す。
// hashes の要素数がタイル数と合わなければ全タイルを計算する
void HashMarkedTiles(const std::vector<uint8_t>& frame, const TileGrid& grid,
                     const std::vector<uint8_t>& marks, std::vector<uint32_t>* hashes);

// rects のどれかに重なるタイルに 1、それ以外に 0 を付ける（marks は行優先、タイル数ぶん）。
// 画面からはみ出す部分は切り詰め、幅か高さが 0 以下の矩形は無視する。1 を付けたタイル数を返す
size_t MarkTilesInRects(const TileGrid& grid, const std::vector<PixelRect>& rects,
                        std::vector<uint8_t>* marks);

// marks が 1 のタイルを、タイル行ごとに横へ続く範囲でまとめた画素矩形にする（行優先、端は切り詰め）。
// 部分的な読み戻しで、GPU からのコピーと CPU への書き写しの回数を減らすために使う
void MarkedTileRuns(const TileGrid& grid, const std::vector<uint8_t>& marks,
                    std::vector<PixelRect>* runs);

// frame と previous（前フレームの画素）を、candidates（行優先の印）が 1 のタイルだけ
// 行ごとに memcmp で比べる。違うタイルは previous に写し、changed に 1 を付ける（他は 0）。
// candidates が空なら全タイルを比べる。変化したタイル数を返す。
//
// previous の大きさが frame と合わないとき（接続直後・解像度変更）は、frame を丸ごと写して
// 全タイルを変化扱いにする。フレームごとに全画面の FNV-1a を回さないための入口で、
// ハッシュは変化したタイルだけ HashMarkedTiles で計算し直す
size_t UpdateChangedTiles(const std::vector<uint8_t>& frame, const TileGrid& grid,
                          const std::vector<uint8_t>& candidates, std::vector<uint8_t>* previous,
                          std::vector<uint8_t>* changed);

// 送るタイルを決める。
//
// - keyframe か resendAll なら全タイル
// - それ以外は changed（行優先の印）が 1 のタイル。changed の要素数が合わなければ全タイル
// - resendTiles は変化の有無にかかわらず加える（範囲外のインデックスは捨てる）
//
// tiles は行優先で重複なし。changedCount には「画面が変わったタイル数」だけを入れる
// （再送要求ぶんは含めない。送信停止の判定と統計に使う）
void CollectTiles(const TileGrid& grid, const std::vector<uint8_t>& changed, bool keyframe,
                  const std::vector<TileIndex>& resendTiles, bool resendAll,
                  std::vector<uint8_t>* marks, std::vector<TileIndex>* tiles,
                  size_t* changedCount);

}  // namespace qvdp
