#include "tiles.h"

#include <algorithm>

namespace qvdp {

TileGrid MakeTileGrid(int width, int height, int tileSize) {
    TileGrid grid;
    grid.width = width;
    grid.height = height;
    grid.tileSize = tileSize;
    grid.tilesX = (width + tileSize - 1) / tileSize;
    grid.tilesY = (height + tileSize - 1) / tileSize;
    return grid;
}

void CopyTile(const std::vector<uint8_t>& frame, const TileGrid& grid, int tx, int ty,
              std::vector<uint8_t>* out) {
    const int tileW = grid.TileWidth(tx);
    const int tileH = grid.TileHeight(ty);
    const size_t rowBytes = static_cast<size_t>(tileW) * 4;
    const size_t stride = static_cast<size_t>(grid.width) * 4;

    out->resize(rowBytes * static_cast<size_t>(tileH));
    for (int row = 0; row < tileH; ++row) {
        const size_t src = (static_cast<size_t>(ty * grid.tileSize + row)) * stride +
                           static_cast<size_t>(tx * grid.tileSize) * 4;
        std::copy(frame.begin() + static_cast<ptrdiff_t>(src),
                  frame.begin() + static_cast<ptrdiff_t>(src + rowBytes),
                  out->begin() + static_cast<ptrdiff_t>(rowBytes * static_cast<size_t>(row)));
    }
}

bool PackBgraRows(const uint8_t* src, size_t srcPitch, int width, int height,
                  std::vector<uint8_t>* out) {
    if (width <= 0 || height <= 0) {
        return false;
    }
    const size_t rowBytes = static_cast<size_t>(width) * 4;
    if (srcPitch < rowBytes) {
        return false;
    }
    out->resize(rowBytes * static_cast<size_t>(height));
    if (srcPitch == rowBytes) {
        // 余りがなければ 1 回で写せる
        std::copy(src, src + out->size(), out->begin());
        return true;
    }
    for (int row = 0; row < height; ++row) {
        const uint8_t* line = src + srcPitch * static_cast<size_t>(row);
        std::copy(line, line + rowBytes,
                  out->begin() + static_cast<ptrdiff_t>(rowBytes * static_cast<size_t>(row)));
    }
    return true;
}

void HashAllTiles(const std::vector<uint8_t>& frame, const TileGrid& grid,
                  std::vector<uint32_t>* hashes) {
    hashes->assign(static_cast<size_t>(grid.TileCount()), 0);
    // 行ごとに続けてハッシュを回す。タイルを組み立てるコピーを省くため CopyTile は使わない
    const size_t stride = static_cast<size_t>(grid.width) * 4;
    for (int ty = 0; ty < grid.tilesY; ++ty) {
        const int tileH = grid.TileHeight(ty);
        for (int tx = 0; tx < grid.tilesX; ++tx) {
            const size_t rowBytes = static_cast<size_t>(grid.TileWidth(tx)) * 4;
            uint32_t hash = kFnvOffsetBasis;
            for (int row = 0; row < tileH; ++row) {
                const size_t src = (static_cast<size_t>(ty * grid.tileSize + row)) * stride +
                                   static_cast<size_t>(tx * grid.tileSize) * 4;
                hash = Fnv1a32Update(hash, frame.data() + src, rowBytes);
            }
            (*hashes)[static_cast<size_t>(ty) * static_cast<size_t>(grid.tilesX) +
                      static_cast<size_t>(tx)] = hash;
        }
    }
}

void CollectTiles(const TileGrid& grid, const std::vector<uint32_t>& hashes,
                  const std::vector<uint32_t>& previousHashes, bool keyframe,
                  const std::vector<TileIndex>& resendTiles, bool resendAll,
                  std::vector<uint8_t>* marks, std::vector<TileIndex>* tiles,
                  size_t* changedCount) {
    const size_t tileCount = static_cast<size_t>(grid.TileCount());
    marks->assign(tileCount, 0);
    *changedCount = 0;

    if (hashes.size() == tileCount && previousHashes.size() == tileCount) {
        for (size_t i = 0; i < tileCount; ++i) {
            if (hashes[i] != previousHashes[i]) {
                (*marks)[i] = 1;
                ++(*changedCount);
            }
        }
    } else {
        // 前フレームがない（接続直後）ときは全タイルが変化扱い
        marks->assign(tileCount, 1);
        *changedCount = tileCount;
    }

    if (keyframe || resendAll) {
        marks->assign(tileCount, 1);
    }
    for (const TileIndex& tile : resendTiles) {
        // 受信時にも範囲を見ているが、書き込む直前にもう一度確かめる。
        // tile.x が tilesX を超えると別の行のタイルに化けるので、x と y を個別に見る
        if (tile.x >= grid.tilesX || tile.y >= grid.tilesY) {
            continue;
        }
        const size_t index =
            static_cast<size_t>(tile.y) * static_cast<size_t>(grid.tilesX) + tile.x;
        if (index < marks->size()) {
            (*marks)[index] = 1;
        }
    }

    tiles->clear();
    for (int ty = 0; ty < grid.tilesY; ++ty) {
        for (int tx = 0; tx < grid.tilesX; ++tx) {
            if ((*marks)[static_cast<size_t>(ty) * static_cast<size_t>(grid.tilesX) + tx]) {
                TileIndex index;
                index.x = static_cast<uint16_t>(tx);
                index.y = static_cast<uint16_t>(ty);
                tiles->push_back(index);
            }
        }
    }
}

}  // namespace qvdp
