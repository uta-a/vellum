// FNV-1a の値と、タイル分割（端の切り詰め）を確認する
#undef NDEBUG
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "tiles.h"

using namespace qvdp;

namespace {

uint32_t HashString(const char* text) {
    return Fnv1a32(reinterpret_cast<const uint8_t*>(text), std::strlen(text));
}

void TestFnv1a() {
    // FNV-1a 32bit の既知の値。Quest 側と値が一致しなければ同期が成立しない
    assert(Fnv1a32(nullptr, 0) == 0x811c9dc5u);  // offset basis
    assert(HashString("a") == 0xe40c292cu);
    assert(HashString("foobar") == 0xbf9cf968u);
    // 1 バイト違えば別の値になる
    assert(HashString("foobar") != HashString("foobas"));

    // 分けて回しても通しで回しても同じ（HashAllTiles が行ごとに続ける前提）
    const uint8_t data[] = {1, 2, 3, 4, 5, 6, 7, 8};
    const uint32_t split = Fnv1a32Update(Fnv1a32(data, 3), data + 3, 5);
    assert(split == Fnv1a32(data, sizeof(data)));
}

void TestGrid() {
    const TileGrid grid = MakeTileGrid(1280, 800);
    assert(grid.tileSize == 64);
    assert(grid.tilesX == 20);
    assert(grid.tilesY == 13);
    assert(grid.TileCount() == 260);
    // 最下段は高さ 32px に切り詰められる（800 = 64*12 + 32）
    assert(grid.TileHeight(11) == 64);
    assert(grid.TileHeight(12) == 32);
    assert(grid.TileWidth(19) == 64);
    assert(grid.TileBytes(0, 0) == 64u * 64u * 4u);
    assert(grid.TileBytes(19, 12) == 64u * 32u * 4u);

    // 幅も高さも 64 の倍数でない場合
    const TileGrid odd = MakeTileGrid(1000, 700);
    assert(odd.tilesX == 16);
    assert(odd.tilesY == 11);
    assert(odd.TileWidth(15) == 40);   // 1000 - 64*15
    assert(odd.TileHeight(10) == 60);  // 700 - 64*10
    assert(odd.TileBytes(15, 10) == 40u * 60u * 4u);

    // 1 タイルに満たない画面
    const TileGrid tiny = MakeTileGrid(10, 5);
    assert(tiny.tilesX == 1 && tiny.tilesY == 1);
    assert(tiny.TileWidth(0) == 10 && tiny.TileHeight(0) == 5);
}

// ピクセルに座標を埋め込んだフレームを作る
std::vector<uint8_t> MakeFrame(const TileGrid& grid) {
    std::vector<uint8_t> frame(static_cast<size_t>(grid.width) * grid.height * 4);
    for (int y = 0; y < grid.height; ++y) {
        for (int x = 0; x < grid.width; ++x) {
            uint8_t* pixel = frame.data() + (static_cast<size_t>(y) * grid.width + x) * 4;
            pixel[0] = static_cast<uint8_t>(x);
            pixel[1] = static_cast<uint8_t>(y);
            pixel[2] = static_cast<uint8_t>(x + y);
            pixel[3] = 0xff;
        }
    }
    return frame;
}

void TestCopyTile() {
    const TileGrid grid = MakeTileGrid(1000, 700);
    const std::vector<uint8_t> frame = MakeFrame(grid);

    std::vector<uint8_t> tile;
    // 端のタイル（40×60）が切り詰められて、正しい位置から取れている
    CopyTile(frame, grid, 15, 10, &tile);
    assert(tile.size() == grid.TileBytes(15, 10));
    for (int row = 0; row < grid.TileHeight(10); ++row) {
        for (int col = 0; col < grid.TileWidth(15); ++col) {
            const uint8_t* pixel =
                tile.data() + (static_cast<size_t>(row) * grid.TileWidth(15) + col) * 4;
            assert(pixel[0] == static_cast<uint8_t>(15 * 64 + col));
            assert(pixel[1] == static_cast<uint8_t>(10 * 64 + row));
        }
    }

    // 中央のタイルは 64×64
    CopyTile(frame, grid, 3, 4, &tile);
    assert(tile.size() == 64u * 64u * 4u);
    assert(tile[0] == static_cast<uint8_t>(3 * 64));
    assert(tile[1] == static_cast<uint8_t>(4 * 64));
}

void TestPackBgraRows() {
    // 3×2 の画像を、行末に 8 バイトの余りがある RowPitch で並べる（Map の結果を模す）
    const int width = 3;
    const int height = 2;
    const size_t rowBytes = static_cast<size_t>(width) * 4;
    const size_t pitch = rowBytes + 8;
    std::vector<uint8_t> pitched(pitch * height, 0xee);  // 余りは 0xee で埋めておく
    for (int y = 0; y < height; ++y) {
        for (size_t i = 0; i < rowBytes; ++i) {
            pitched[pitch * y + i] = static_cast<uint8_t>(y * 100 + i);
        }
    }

    std::vector<uint8_t> packed;
    assert(PackBgraRows(pitched.data(), pitch, width, height, &packed));
    assert(packed.size() == rowBytes * height);
    for (int y = 0; y < height; ++y) {
        for (size_t i = 0; i < rowBytes; ++i) {
            assert(packed[rowBytes * y + i] == static_cast<uint8_t>(y * 100 + i));
        }
    }
    // 余りのバイトは 1 つも混ざらない
    for (uint8_t value : packed) {
        assert(value != 0xee);
    }

    // RowPitch が width*4 ちょうどなら、そのまま写る
    std::vector<uint8_t> tight(rowBytes * height);
    for (size_t i = 0; i < tight.size(); ++i) {
        tight[i] = static_cast<uint8_t>(i * 7);
    }
    assert(PackBgraRows(tight.data(), rowBytes, width, height, &packed));
    assert(packed == tight);

    // 前の中身より小さい画像を詰めても、サイズは新しい画像に合わせて縮む
    assert(PackBgraRows(tight.data(), rowBytes, 1, 1, &packed));
    assert(packed.size() == 4u);

    // RowPitch が行より短い・寸法が 0 は拒否し、out には触らない
    packed.assign(5, 0x11);
    assert(!PackBgraRows(tight.data(), rowBytes - 1, width, height, &packed));
    assert(!PackBgraRows(tight.data(), rowBytes, 0, height, &packed));
    assert(!PackBgraRows(tight.data(), rowBytes, width, 0, &packed));
    assert(packed.size() == 5u && packed[0] == 0x11);

    // 詰めた結果はそのまま HashAllTiles に渡せる（キャプチャ経路と同じ使い方）
    const TileGrid grid = MakeTileGrid(130, 70);  // 3×2 タイル、端は切り詰め
    const std::vector<uint8_t> frame = MakeFrame(grid);
    const size_t gridRow = static_cast<size_t>(grid.width) * 4;
    const size_t gridPitch = gridRow + 64;  // 256 バイト境界に揃えたような余り
    std::vector<uint8_t> mapped(gridPitch * grid.height, 0);
    for (int y = 0; y < grid.height; ++y) {
        std::memcpy(mapped.data() + gridPitch * y, frame.data() + gridRow * y, gridRow);
    }
    assert(PackBgraRows(mapped.data(), gridPitch, grid.width, grid.height, &packed));
    assert(packed == frame);
    std::vector<uint32_t> fromPacked;
    std::vector<uint32_t> fromFrame;
    HashAllTiles(packed, grid, &fromPacked);
    HashAllTiles(frame, grid, &fromFrame);
    assert(fromPacked == fromFrame);
}

void TestHashAllTiles() {
    const TileGrid grid = MakeTileGrid(1000, 700);
    std::vector<uint8_t> frame = MakeFrame(grid);

    std::vector<uint32_t> hashes;
    HashAllTiles(frame, grid, &hashes);
    assert(hashes.size() == static_cast<size_t>(grid.TileCount()));

    // タイルを切り出してハッシュしたものと一致する（行優先）
    std::vector<uint8_t> tile;
    for (int ty = 0; ty < grid.tilesY; ++ty) {
        for (int tx = 0; tx < grid.tilesX; ++tx) {
            CopyTile(frame, grid, tx, ty, &tile);
            assert(hashes[static_cast<size_t>(ty) * grid.tilesX + tx] ==
                   Fnv1a32(tile.data(), tile.size()));
        }
    }

    // 1 ピクセル変えたら、そのタイルのハッシュだけが変わる
    const int x = 200;
    const int y = 300;
    frame[(static_cast<size_t>(y) * grid.width + x) * 4] ^= 0x01;
    std::vector<uint32_t> updated;
    HashAllTiles(frame, grid, &updated);
    const size_t changed = static_cast<size_t>(y / 64) * grid.tilesX + (x / 64);
    for (size_t i = 0; i < hashes.size(); ++i) {
        assert((hashes[i] != updated[i]) == (i == changed));
    }
}

void TestCollectTiles() {
    const TileGrid grid = MakeTileGrid(1280, 800);  // 20x13
    const size_t count = static_cast<size_t>(grid.TileCount());
    std::vector<uint8_t> changedMarks(count, 0);
    std::vector<uint8_t> marks;
    std::vector<TileIndex> tiles;
    size_t changed = 0;

    // 変化なし
    CollectTiles(grid, changedMarks, false, {}, false, &marks, &tiles, &changed);
    assert(changed == 0);
    assert(tiles.empty());

    // 変化の印がない（接続直後）なら全タイル
    CollectTiles(grid, {}, true, {}, false, &marks, &tiles, &changed);
    assert(changed == count);
    assert(tiles.size() == count);

    // 変化した 2 タイルだけを行優先で返す
    changedMarks[static_cast<size_t>(3) * grid.tilesX + 7] = 1;  // (7, 3)
    changedMarks[static_cast<size_t>(1) * grid.tilesX + 2] = 1;  // (2, 1)
    CollectTiles(grid, changedMarks, false, {}, false, &marks, &tiles, &changed);
    assert(changed == 2);
    assert(tiles.size() == 2);
    assert(tiles[0].x == 2 && tiles[0].y == 1);
    assert(tiles[1].x == 7 && tiles[1].y == 3);

    // 再送要求を足す。変化タイルと重なっても 1 度しか出てこない
    std::vector<TileIndex> resend;
    resend.push_back({2, 1});   // 変化タイルと同じ
    resend.push_back({0, 0});
    resend.push_back({19, 12});
    resend.push_back({19, 12});  // 重複
    CollectTiles(grid, changedMarks, false, resend, false, &marks, &tiles, &changed);
    assert(changed == 2);  // changedCount には再送ぶんを含めない
    assert(tiles.size() == 4);
    assert(tiles[0].x == 0 && tiles[0].y == 0);
    assert(tiles[1].x == 2 && tiles[1].y == 1);
    assert(tiles[2].x == 7 && tiles[2].y == 3);
    assert(tiles[3].x == 19 && tiles[3].y == 12);

    // 範囲外のインデックスは捨てる（受信側の検証をすり抜けても落ちない）
    std::vector<TileIndex> bad;
    bad.push_back({static_cast<uint16_t>(grid.tilesX), 0});
    bad.push_back({0, static_cast<uint16_t>(grid.tilesY)});
    bad.push_back({0xffff, 0xffff});
    CollectTiles(grid, changedMarks, false, bad, false, &marks, &tiles, &changed);
    assert(tiles.size() == 2);  // 変化した 2 タイルだけ

    // count=0 の再送要求（resendAll）は全タイル。changedCount は変化ぶんのまま
    CollectTiles(grid, changedMarks, false, {}, true, &marks, &tiles, &changed);
    assert(changed == 2);
    assert(tiles.size() == count);
    for (size_t i = 0; i < count; ++i) {
        assert(tiles[i].x == static_cast<uint16_t>(i % grid.tilesX));
        assert(tiles[i].y == static_cast<uint16_t>(i / grid.tilesX));
    }
}

void TestCopyBgraRect() {
    // 行末に余りのある 130×70 の画像から、(3, 2) 起点の 5×4 だけを写す
    const TileGrid grid = MakeTileGrid(130, 70);
    const std::vector<uint8_t> source = MakeFrame(grid);
    const size_t stride = static_cast<size_t>(grid.width) * 4;
    const size_t pitch = stride + 16;
    std::vector<uint8_t> pitched(pitch * grid.height, 0xee);
    for (int y = 0; y < grid.height; ++y) {
        std::memcpy(pitched.data() + pitch * y, source.data() + stride * y, stride);
    }

    std::vector<uint8_t> frame(source.size(), 0);
    PixelRect rect;
    rect.x = 3;
    rect.y = 2;
    rect.width = 5;
    rect.height = 4;
    assert(CopyBgraRect(pitched.data(), pitch, grid.width, grid.height, rect, &frame));
    for (int y = 0; y < grid.height; ++y) {
        for (int x = 0; x < grid.width; ++x) {
            const size_t offset = stride * y + static_cast<size_t>(x) * 4;
            const bool inside = x >= 3 && x < 8 && y >= 2 && y < 6;
            for (int c = 0; c < 4; ++c) {
                assert(frame[offset + c] == (inside ? source[offset + c] : 0));
            }
        }
    }

    // 画面全体も写せる
    rect = PixelRect{0, 0, grid.width, grid.height};
    assert(CopyBgraRect(pitched.data(), pitch, grid.width, grid.height, rect, &frame));
    assert(frame == source);

    // はみ出す・空の矩形、短い pitch、大きさの合わない frame は拒否し、frame に触らない
    std::vector<uint8_t> untouched(source.size(), 0x11);
    const PixelRect bad[] = {
        {-1, 0, 5, 5}, {0, -1, 5, 5}, {126, 0, 5, 5}, {0, 66, 5, 5},
        {0, 0, 0, 5},  {0, 0, 5, 0},  {0, 0, 131, 1},
    };
    for (const PixelRect& r : bad) {
        assert(!CopyBgraRect(pitched.data(), pitch, grid.width, grid.height, r, &untouched));
    }
    rect = PixelRect{0, 0, 1, 1};
    assert(!CopyBgraRect(pitched.data(), stride - 1, grid.width, grid.height, rect, &untouched));
    std::vector<uint8_t> small(source.size() - 4, 0x11);
    assert(!CopyBgraRect(pitched.data(), pitch, grid.width, grid.height, rect, &small));
    for (uint8_t value : untouched) {
        assert(value == 0x11);
    }
}

void TestMarkTilesInRects() {
    const TileGrid grid = MakeTileGrid(1000, 700);  // 16x11、端は 40px / 60px
    std::vector<uint8_t> marks;
    auto marked = [&](int tx, int ty) {
        return marks[static_cast<size_t>(ty) * grid.tilesX + tx] != 0;
    };

    // 矩形がなければ何も付かない
    assert(MarkTilesInRects(grid, {}, &marks) == 0);
    assert(marks.size() == static_cast<size_t>(grid.TileCount()));

    // 1 タイルの内側
    assert(MarkTilesInRects(grid, {{70, 70, 10, 10}}, &marks) == 1);
    assert(marked(1, 1));

    // タイル境界ちょうどで終わる矩形は、次のタイルに印を付けない（右端・下端は含まない）
    assert(MarkTilesInRects(grid, {{0, 0, 64, 64}}, &marks) == 1);
    assert(marked(0, 0) && !marked(1, 0) && !marked(0, 1));

    // 1px でも境界を越えれば隣も付く。2×2 タイル
    assert(MarkTilesInRects(grid, {{63, 63, 2, 2}}, &marks) == 4);
    assert(marked(0, 0) && marked(1, 0) && marked(0, 1) && marked(1, 1));

    // 重なる矩形は数を重ねない
    assert(MarkTilesInRects(grid, {{0, 0, 10, 10}, {5, 5, 10, 10}, {200, 300, 1, 1}}, &marks) ==
           2);
    assert(marked(0, 0) && marked(3, 4));

    // 画面からはみ出す部分は切り詰める。空の矩形・画面外の矩形は無視
    assert(MarkTilesInRects(grid, {{990, 690, 100, 100}}, &marks) == 1);
    assert(marked(15, 10));
    assert(MarkTilesInRects(grid,
                            {{-50, -50, 60, 60},
                             {10, 10, 0, 5},
                             {10, 10, 5, -1},
                             {1000, 0, 5, 5},
                             {0, 700, 5, 5},
                             {-100, 0, 50, 5},
                             {0x7fffff00, 0x7fffff00, 0x7fffffff, 0x7fffffff}},
                            &marks) == 1);
    assert(marked(0, 0));

    // 画面全体
    assert(MarkTilesInRects(grid, {{0, 0, 1000, 700}}, &marks) ==
           static_cast<size_t>(grid.TileCount()));
}

void TestMarkedTileRuns() {
    const TileGrid grid = MakeTileGrid(1000, 700);  // 16x11
    std::vector<uint8_t> marks(static_cast<size_t>(grid.TileCount()), 0);
    auto mark = [&](int tx, int ty) { marks[static_cast<size_t>(ty) * grid.tilesX + tx] = 1; };
    std::vector<PixelRect> runs;

    MarkedTileRuns(grid, marks, &runs);
    assert(runs.empty());

    // 行 0 に 2 つの範囲、行 10（下端、高さ 60）に右端まで続く範囲
    mark(1, 0);
    mark(2, 0);
    mark(3, 0);
    mark(5, 0);
    mark(14, 10);
    mark(15, 10);
    MarkedTileRuns(grid, marks, &runs);
    assert(runs.size() == 3);
    assert(runs[0].x == 64 && runs[0].y == 0 && runs[0].width == 192 && runs[0].height == 64);
    assert(runs[1].x == 320 && runs[1].y == 0 && runs[1].width == 64 && runs[1].height == 64);
    // 右端のタイルは幅 40 に切り詰められている（896 + 64 + 40 = 1000）
    assert(runs[2].x == 896 && runs[2].y == 640 && runs[2].width == 104 &&
           runs[2].height == 60);

    // 範囲の和は印のタイルと一致する（MarkTilesInRects に戻すと同じ印になる）
    std::vector<uint8_t> back;
    MarkTilesInRects(grid, runs, &back);
    assert(back == marks);

    // 要素数が合わない印は無視する
    MarkedTileRuns(grid, std::vector<uint8_t>(3, 1), &runs);
    assert(runs.empty());
}

void TestUpdateChangedTiles() {
    const TileGrid grid = MakeTileGrid(1000, 700);  // 16x11
    const size_t count = static_cast<size_t>(grid.TileCount());
    std::vector<uint8_t> frame = MakeFrame(grid);
    std::vector<uint8_t> previous;
    std::vector<uint8_t> changed;

    // 前フレームがなければ丸ごと写して全タイル変化
    assert(UpdateChangedTiles(frame, grid, {}, &previous, &changed) == count);
    assert(previous == frame);
    assert(changed == std::vector<uint8_t>(count, 1));

    // 同じ内容なら変化なし
    assert(UpdateChangedTiles(frame, grid, {}, &previous, &changed) == 0);
    assert(changed == std::vector<uint8_t>(count, 0));

    // タイル (3, 4) の最終行と、端のタイル (15, 10) の右下の 1 ピクセルを変える
    auto pixel = [&](int x, int y) { return (static_cast<size_t>(y) * grid.width + x) * 4; };
    frame[pixel(200, 4 * 64 + 63)] ^= 0x01;
    frame[pixel(999, 699) + 3] ^= 0x80;
    assert(UpdateChangedTiles(frame, grid, {}, &previous, &changed) == 2);
    for (size_t i = 0; i < count; ++i) {
        const bool expected = i == static_cast<size_t>(4) * grid.tilesX + 3 ||
                              i == static_cast<size_t>(10) * grid.tilesX + 15;
        assert((changed[i] != 0) == expected);
    }
    // 変化したタイルは previous に写っている
    assert(previous == frame);

    // 候補のタイルだけを比べる。候補外の変化は見ない（previous にも写さない）
    frame[pixel(10, 10)] ^= 0x01;     // (0, 0)
    frame[pixel(700, 300)] ^= 0x01;   // (10, 4)
    std::vector<uint8_t> candidates(count, 0);
    candidates[static_cast<size_t>(4) * grid.tilesX + 10] = 1;
    candidates[static_cast<size_t>(1) * grid.tilesX + 1] = 1;  // 候補だが変わっていない
    assert(UpdateChangedTiles(frame, grid, candidates, &previous, &changed) == 1);
    assert(changed[static_cast<size_t>(4) * grid.tilesX + 10] == 1);
    assert(changed[0] == 0);
    assert(previous[pixel(700, 300)] == frame[pixel(700, 300)]);
    assert(previous[pixel(10, 10)] != frame[pixel(10, 10)]);

    // 候補の要素数が合わなければ全タイルを比べる（候補外にしていた (0, 0) も拾う）
    assert(UpdateChangedTiles(frame, grid, std::vector<uint8_t>(3, 0), &previous, &changed) == 1);
    assert(changed[0] == 1);
    assert(previous == frame);

    // 解像度が変わった（大きさが合わない）なら丸ごと写して全タイル変化
    const TileGrid smaller = MakeTileGrid(130, 70);
    const std::vector<uint8_t> small = MakeFrame(smaller);
    assert(UpdateChangedTiles(small, smaller, {}, &previous, &changed) ==
           static_cast<size_t>(smaller.TileCount()));
    assert(previous == small);
    assert(changed.size() == static_cast<size_t>(smaller.TileCount()));
}

void TestHashMarkedTiles() {
    const TileGrid grid = MakeTileGrid(1000, 700);
    const size_t count = static_cast<size_t>(grid.TileCount());
    std::vector<uint8_t> frame = MakeFrame(grid);
    std::vector<uint8_t> previous;
    std::vector<uint8_t> changed;
    std::vector<uint32_t> hashes;

    // 要素数が合わなければ全タイルを計算する
    UpdateChangedTiles(frame, grid, {}, &previous, &changed);
    HashMarkedTiles(frame, grid, changed, &hashes);
    std::vector<uint32_t> full;
    HashAllTiles(frame, grid, &full);
    assert(hashes == full);

    // 変化したタイルだけ計算し直せば、全タイルを計算したのと同じになる
    frame[(static_cast<size_t>(300) * grid.width + 200) * 4] ^= 0x01;
    frame[(static_cast<size_t>(650) * grid.width + 990) * 4 + 2] ^= 0x40;
    assert(UpdateChangedTiles(frame, grid, {}, &previous, &changed) == 2);
    HashMarkedTiles(previous, grid, changed, &hashes);
    HashAllTiles(frame, grid, &full);
    assert(hashes == full);

    // 印のないタイルには触らない
    std::vector<uint32_t> stale(count, 7);
    HashMarkedTiles(frame, grid, std::vector<uint8_t>(count, 0), &stale);
    assert(stale == std::vector<uint32_t>(count, 7));
}

// 1 タイルちょうどの矩形
PixelRect TileRect(int tx, int ty) {
    PixelRect rect;
    rect.x = tx * kTileSize;
    rect.y = ty * kTileSize;
    rect.width = kTileSize;
    rect.height = kTileSize;
    return rect;
}

void TestPendingChangesUnion() {
    const TileGrid grid = MakeTileGrid(1000, 700);  // 16x11
    const size_t count = static_cast<size_t>(grid.TileCount());
    PendingChanges pending;
    assert(!pending.Updated());

    // 更新のないフレームは何も溜めない
    const std::vector<PixelRect> first = {TileRect(1, 0)};
    pending.Add(grid, false, &first);
    assert(!pending.Updated());

    // 2 フレームぶんの変化領域は和になる
    const std::vector<PixelRect> second = {TileRect(2, 3), TileRect(1, 0)};
    const std::vector<PixelRect> third = {TileRect(15, 10)};
    pending.Add(grid, true, &second);
    pending.Add(grid, true, &third);
    assert(pending.Updated());
    std::vector<uint8_t> expected(count, 0);
    expected[static_cast<size_t>(0) * grid.tilesX + 1] = 1;
    expected[static_cast<size_t>(3) * grid.tilesX + 2] = 1;
    expected[static_cast<size_t>(10) * grid.tilesX + 15] = 1;
    assert(pending.Candidates() == expected);

    // 空の変化領域（更新はあったが範囲なし）は印を増やさない
    const std::vector<PixelRect> none;
    pending.Add(grid, true, &none);
    assert(pending.Candidates() == expected);
}

void TestPendingChangesAll() {
    const TileGrid grid = MakeTileGrid(1000, 700);
    const std::vector<PixelRect> rects = {TileRect(4, 4)};

    // 範囲不明のフレームが 1 つでもあれば全タイル（空の印）。
    // 後から範囲の分かるフレームが来ても戻らない
    PendingChanges pending;
    pending.Add(grid, true, &rects);
    pending.Add(grid, true, nullptr);
    assert(pending.Updated());
    assert(pending.Candidates().empty());
    pending.Add(grid, true, &rects);
    assert(pending.Candidates().empty());

    // 最初のフレームが範囲不明でも同じ
    PendingChanges unknownFirst;
    unknownFirst.Add(grid, true, nullptr);
    assert(unknownFirst.Updated());
    assert(unknownFirst.Candidates().empty());

    // タイル数が変わった（grid が変わった）なら全タイル
    PendingChanges resized;
    resized.Add(grid, true, &rects);
    assert(resized.Candidates().size() == static_cast<size_t>(grid.TileCount()));
    const TileGrid smaller = MakeTileGrid(130, 70);
    const std::vector<PixelRect> small = {TileRect(0, 0)};
    resized.Add(smaller, true, &small);
    assert(resized.Updated());
    assert(resized.Candidates().empty());
}

void TestPendingChangesReset() {
    using Clock = std::chrono::steady_clock;
    const TileGrid grid = MakeTileGrid(1000, 700);
    PendingChanges pending;
    pending.Add(grid, true, nullptr);

    // 見送ったフレームの時刻は最初のものだけを残す
    const Clock::time_point base = Clock::now();
    Clock::time_point captured;
    Clock::time_point arrived;
    assert(!pending.SkippedFrameTiming(&captured, &arrived));
    pending.NoteSkippedFrame(base, base + std::chrono::milliseconds(2));
    pending.NoteSkippedFrame(base + std::chrono::milliseconds(20),
                             base + std::chrono::milliseconds(22));
    assert(pending.SkippedFrameTiming(&captured, &arrived));
    assert(captured == base);
    assert(arrived == base + std::chrono::milliseconds(2));

    // Reset 後は何も溜まっていない（全タイルの印も時刻も消える）
    pending.Reset();
    assert(!pending.Updated());
    assert(pending.Candidates().empty());
    assert(!pending.SkippedFrameTiming(&captured, &arrived));

    // Reset 後は範囲の分かるフレームで印を作り直せる（全タイルのまま残らない）
    const std::vector<PixelRect> rects = {TileRect(3, 2)};
    pending.Add(grid, true, &rects);
    std::vector<uint8_t> expected(static_cast<size_t>(grid.TileCount()), 0);
    expected[static_cast<size_t>(2) * grid.tilesX + 3] = 1;
    assert(pending.Candidates() == expected);
}

void TestPendingChangesWithUpdateChangedTiles() {
    const TileGrid grid = MakeTileGrid(1000, 700);
    const size_t count = static_cast<size_t>(grid.TileCount());
    std::vector<uint8_t> frame = MakeFrame(grid);
    std::vector<uint8_t> previous;
    std::vector<uint8_t> changed;
    UpdateChangedTiles(frame, grid, {}, &previous, &changed);  // 送った画面
    auto pixel = [&](int x, int y) { return (static_cast<size_t>(y) * grid.width + x) * 4; };

    // 見送った 2 フレームで別々のタイルが変わった。previous は更新しない
    PendingChanges pending;
    frame[pixel(5 * 64 + 1, 1 * 64 + 1)] ^= 0x01;  // (5, 1)
    const std::vector<PixelRect> first = {TileRect(5, 1)};
    pending.Add(grid, true, &first);
    frame[pixel(999, 699)] ^= 0x01;  // (15, 10)
    frame[pixel(0, 0)] ^= 0x01;      // (0, 0)
    const std::vector<PixelRect> second = {TileRect(15, 10), TileRect(0, 0)};
    pending.Add(grid, true, &second);

    // 溜めた印で比べると、2 フレームぶんの変化（印の和）がそのまま changed になる
    assert(UpdateChangedTiles(frame, grid, pending.Candidates(), &previous, &changed) == 3);
    assert(changed == pending.Candidates());
    assert(previous == frame);

    // 印があっても内容が変わっていないタイル（8, 8）は changed に入らない
    pending.Reset();
    frame[pixel(64 * 7, 64 * 7)] ^= 0x01;  // (7, 7)
    const std::vector<PixelRect> changedBack = {TileRect(7, 7), TileRect(8, 8)};
    pending.Add(grid, true, &changedBack);
    assert(UpdateChangedTiles(frame, grid, pending.Candidates(), &previous, &changed) == 1);
    std::vector<uint8_t> expected(count, 0);
    expected[static_cast<size_t>(7) * grid.tilesX + 7] = 1;
    assert(changed == expected);
}

}  // namespace

int main() {
    TestFnv1a();
    TestGrid();
    TestCopyTile();
    TestPackBgraRows();
    TestHashAllTiles();
    TestCollectTiles();
    TestCopyBgraRect();
    TestMarkTilesInRects();
    TestMarkedTileRuns();
    TestUpdateChangedTiles();
    TestHashMarkedTiles();
    TestPendingChangesUnion();
    TestPendingChangesAll();
    TestPendingChangesReset();
    TestPendingChangesWithUpdateChangedTiles();
    std::printf("test_tiles: ok\n");
    return 0;
}
