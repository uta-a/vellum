// FNV-1a の値と、タイル分割（端の切り詰め）を確認する
#undef NDEBUG
#include <cassert>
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
    std::vector<uint32_t> previous(count, 0);
    std::vector<uint32_t> hashes(count, 0);
    std::vector<uint8_t> marks;
    std::vector<TileIndex> tiles;
    size_t changed = 0;

    // 変化なし
    CollectTiles(grid, hashes, previous, false, {}, false, &marks, &tiles, &changed);
    assert(changed == 0);
    assert(tiles.empty());

    // 前フレームがない（接続直後）なら全タイル
    CollectTiles(grid, hashes, {}, true, {}, false, &marks, &tiles, &changed);
    assert(changed == count);
    assert(tiles.size() == count);

    // 変化した 2 タイルだけを行優先で返す
    hashes[static_cast<size_t>(3) * grid.tilesX + 7] = 1;  // (7, 3)
    hashes[static_cast<size_t>(1) * grid.tilesX + 2] = 1;  // (2, 1)
    CollectTiles(grid, hashes, previous, false, {}, false, &marks, &tiles, &changed);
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
    CollectTiles(grid, hashes, previous, false, resend, false, &marks, &tiles, &changed);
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
    CollectTiles(grid, hashes, previous, false, bad, false, &marks, &tiles, &changed);
    assert(tiles.size() == 2);  // 変化した 2 タイルだけ

    // count=0 の再送要求（resendAll）は全タイル。changedCount は変化ぶんのまま
    CollectTiles(grid, hashes, previous, false, {}, true, &marks, &tiles, &changed);
    assert(changed == 2);
    assert(tiles.size() == count);
    for (size_t i = 0; i < count; ++i) {
        assert(tiles[i].x == static_cast<uint16_t>(i % grid.tilesX));
        assert(tiles[i].y == static_cast<uint16_t>(i / grid.tilesX));
    }
}

}  // namespace

int main() {
    TestFnv1a();
    TestGrid();
    TestCopyTile();
    TestPackBgraRows();
    TestHashAllTiles();
    TestCollectTiles();
    std::printf("test_tiles: ok\n");
    return 0;
}
