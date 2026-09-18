#include "tiles.h"

#include <algorithm>
#include <cstring>

namespace qvdp {

namespace {

// タイル (tx, ty) の先頭行の、行の余りのない BGRA8 画像内でのバイト位置
size_t TileOffset(const TileGrid& grid, int tx, int ty, int row) {
    const size_t stride = static_cast<size_t>(grid.width) * 4;
    return static_cast<size_t>(ty * grid.tileSize + row) * stride +
           static_cast<size_t>(tx * grid.tileSize) * 4;
}

uint32_t HashTile(const std::vector<uint8_t>& frame, const TileGrid& grid, int tx, int ty) {
    // 行ごとに続けてハッシュを回す。タイルを組み立てるコピーを省くため CopyTile は使わない
    const size_t rowBytes = static_cast<size_t>(grid.TileWidth(tx)) * 4;
    uint32_t hash = kFnvOffsetBasis;
    for (int row = 0; row < grid.TileHeight(ty); ++row) {
        hash = Fnv1a32Update(hash, frame.data() + TileOffset(grid, tx, ty, row), rowBytes);
    }
    return hash;
}

}  // namespace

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

bool CopyBgraRect(const uint8_t* src, size_t srcPitch, int width, int height,
                  const PixelRect& rect, std::vector<uint8_t>* frame) {
    if (width <= 0 || height <= 0 || rect.width <= 0 || rect.height <= 0 || rect.x < 0 ||
        rect.y < 0 || rect.x > width - rect.width || rect.y > height - rect.height) {
        return false;
    }
    const size_t stride = static_cast<size_t>(width) * 4;
    if (srcPitch < stride || frame->size() != stride * static_cast<size_t>(height)) {
        return false;
    }
    const size_t rowBytes = static_cast<size_t>(rect.width) * 4;
    const size_t column = static_cast<size_t>(rect.x) * 4;
    for (int row = rect.y; row < rect.y + rect.height; ++row) {
        std::memcpy(frame->data() + stride * static_cast<size_t>(row) + column,
                    src + srcPitch * static_cast<size_t>(row) + column, rowBytes);
    }
    return true;
}

void HashAllTiles(const std::vector<uint8_t>& frame, const TileGrid& grid,
                  std::vector<uint32_t>* hashes) {
    hashes->assign(static_cast<size_t>(grid.TileCount()), 0);
    for (int ty = 0; ty < grid.tilesY; ++ty) {
        for (int tx = 0; tx < grid.tilesX; ++tx) {
            (*hashes)[static_cast<size_t>(ty) * static_cast<size_t>(grid.tilesX) +
                      static_cast<size_t>(tx)] = HashTile(frame, grid, tx, ty);
        }
    }
}

void HashMarkedTiles(const std::vector<uint8_t>& frame, const TileGrid& grid,
                     const std::vector<uint8_t>& marks, std::vector<uint32_t>* hashes) {
    const size_t tileCount = static_cast<size_t>(grid.TileCount());
    if (hashes->size() != tileCount || marks.size() != tileCount) {
        HashAllTiles(frame, grid, hashes);
        return;
    }
    for (int ty = 0; ty < grid.tilesY; ++ty) {
        for (int tx = 0; tx < grid.tilesX; ++tx) {
            const size_t index =
                static_cast<size_t>(ty) * static_cast<size_t>(grid.tilesX) + static_cast<size_t>(tx);
            if (marks[index]) {
                (*hashes)[index] = HashTile(frame, grid, tx, ty);
            }
        }
    }
}

size_t MarkTilesInRects(const TileGrid& grid, const std::vector<PixelRect>& rects,
                        std::vector<uint8_t>* marks) {
    marks->assign(static_cast<size_t>(grid.TileCount()), 0);
    size_t count = 0;
    for (const PixelRect& rect : rects) {
        // 画面に切り詰める。int のあふれを避けるため、端は 64bit で求める
        const int64_t x0 = std::max<int64_t>(rect.x, 0);
        const int64_t y0 = std::max<int64_t>(rect.y, 0);
        const int64_t x1 = std::min<int64_t>(static_cast<int64_t>(rect.x) + rect.width, grid.width);
        const int64_t y1 =
            std::min<int64_t>(static_cast<int64_t>(rect.y) + rect.height, grid.height);
        if (rect.width <= 0 || rect.height <= 0 || x0 >= x1 || y0 >= y1) {
            continue;
        }
        const int tx0 = static_cast<int>(x0 / grid.tileSize);
        const int ty0 = static_cast<int>(y0 / grid.tileSize);
        const int tx1 = static_cast<int>((x1 - 1) / grid.tileSize);
        const int ty1 = static_cast<int>((y1 - 1) / grid.tileSize);
        for (int ty = ty0; ty <= ty1; ++ty) {
            for (int tx = tx0; tx <= tx1; ++tx) {
                uint8_t& mark =
                    (*marks)[static_cast<size_t>(ty) * static_cast<size_t>(grid.tilesX) +
                             static_cast<size_t>(tx)];
                if (!mark) {
                    mark = 1;
                    ++count;
                }
            }
        }
    }
    return count;
}

void MarkedTileRuns(const TileGrid& grid, const std::vector<uint8_t>& marks,
                    std::vector<PixelRect>* runs) {
    runs->clear();
    if (marks.size() != static_cast<size_t>(grid.TileCount())) {
        return;
    }
    for (int ty = 0; ty < grid.tilesY; ++ty) {
        int tx = 0;
        while (tx < grid.tilesX) {
            const size_t rowStart = static_cast<size_t>(ty) * static_cast<size_t>(grid.tilesX);
            if (!marks[rowStart + static_cast<size_t>(tx)]) {
                ++tx;
                continue;
            }
            const int first = tx;
            while (tx < grid.tilesX && marks[rowStart + static_cast<size_t>(tx)]) {
                ++tx;
            }
            PixelRect run;
            run.x = first * grid.tileSize;
            run.y = ty * grid.tileSize;
            // 右端・下端のタイルは切り詰められている
            run.width = (tx - 1) * grid.tileSize + grid.TileWidth(tx - 1) - run.x;
            run.height = grid.TileHeight(ty);
            runs->push_back(run);
        }
    }
}

size_t UpdateChangedTiles(const std::vector<uint8_t>& frame, const TileGrid& grid,
                          const std::vector<uint8_t>& candidates, std::vector<uint8_t>* previous,
                          std::vector<uint8_t>* changed) {
    const size_t tileCount = static_cast<size_t>(grid.TileCount());
    if (previous->size() != frame.size()) {
        *previous = frame;
        changed->assign(tileCount, 1);
        return tileCount;
    }

    changed->assign(tileCount, 0);
    const bool all = candidates.size() != tileCount;
    size_t count = 0;
    for (int ty = 0; ty < grid.tilesY; ++ty) {
        const int tileH = grid.TileHeight(ty);
        for (int tx = 0; tx < grid.tilesX; ++tx) {
            const size_t index =
                static_cast<size_t>(ty) * static_cast<size_t>(grid.tilesX) + static_cast<size_t>(tx);
            if (!all && !candidates[index]) {
                continue;
            }
            const size_t rowBytes = static_cast<size_t>(grid.TileWidth(tx)) * 4;
            // 最初に違う行を探し、そこから下だけを写す（上の行は同じなので写さなくてよい）
            int row = 0;
            while (row < tileH) {
                const size_t offset = TileOffset(grid, tx, ty, row);
                if (std::memcmp(frame.data() + offset, previous->data() + offset, rowBytes) != 0) {
                    break;
                }
                ++row;
            }
            if (row == tileH) {
                continue;
            }
            for (; row < tileH; ++row) {
                const size_t offset = TileOffset(grid, tx, ty, row);
                std::memcpy(previous->data() + offset, frame.data() + offset, rowBytes);
            }
            (*changed)[index] = 1;
            ++count;
        }
    }
    return count;
}

void CollectTiles(const TileGrid& grid, const std::vector<uint8_t>& changed, bool keyframe,
                  const std::vector<TileIndex>& resendTiles, bool resendAll,
                  std::vector<uint8_t>* marks, std::vector<TileIndex>* tiles,
                  size_t* changedCount) {
    const size_t tileCount = static_cast<size_t>(grid.TileCount());
    marks->assign(tileCount, 0);
    *changedCount = 0;

    if (changed.size() == tileCount) {
        for (size_t i = 0; i < tileCount; ++i) {
            if (changed[i]) {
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

void PendingChanges::Add(const TileGrid& grid, bool updated, const std::vector<PixelRect>* rects) {
    if (!updated) {
        return;
    }
    if (all_ || rects == nullptr) {
        SetAll();
        return;
    }
    MarkTilesInRects(grid, *rects, &marks_);
    if (!updated_) {
        candidates_ = marks_;
    } else if (candidates_.size() == marks_.size()) {
        for (size_t i = 0; i < marks_.size(); ++i) {
            candidates_[i] |= marks_[i];
        }
    } else {
        SetAll();
        return;
    }
    updated_ = true;
}

void PendingChanges::NoteSkippedFrame(TimePoint captured, TimePoint arrived) {
    if (skippedTimed_) {
        return;
    }
    skippedTimed_ = true;
    skippedCaptured_ = captured;
    skippedArrived_ = arrived;
}

bool PendingChanges::SkippedFrameTiming(TimePoint* captured, TimePoint* arrived) const {
    if (!skippedTimed_) {
        return false;
    }
    *captured = skippedCaptured_;
    *arrived = skippedArrived_;
    return true;
}

void PendingChanges::Reset() {
    updated_ = false;
    all_ = false;
    candidates_.clear();
    skippedTimed_ = false;
}

void PendingChanges::SetAll() {
    updated_ = true;
    all_ = true;
    candidates_.clear();  // UpdateChangedTiles は空の印を「全タイル」と読む
}

}  // namespace qvdp
