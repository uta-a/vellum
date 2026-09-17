# QVDP（vellum 転送プロトコル）v1

PC 側サーバーと Quest 側クライアントの間の映像転送。TCP、リトルエンディアン。
可逆差分を主経路とし、欠落があると累積的に破綻するため TCP に任せる。

## 画面とタイル

- 画面サイズは `config` で通知する。初期構成は 1280×800。
- タイルは 64×64 固定。タイル座標はピクセルではなくタイル単位のインデックス。
- 端のタイルは切り詰める。1280×800 なら 20 列 × 13 行 = 260 タイル、最下段の 20 枚は高さ 32px。
- ピクセル形式は BGRA8（PC 側キャプチャのまま）。1 タイルの生バイト数は `width*height*4`。

## パケット

すべてのパケットは 16 バイトのヘッダで始まる。

```
u32 magic        = 'QVDP' (0x50445651)
u8  type         0:tile_batch 1:hevc_frame 2:resend_req 3:config 4:tile_hashes
u8  codec        0:raw 1:lz4
u16 frame_seq    フレーム連番（ラップする）
u32 payload_len  ヘッダを除くバイト数
u32 screen_id    予約。現在は常に 0（将来のマルチモニタ用）
```

`payload_len` の上限は 32MiB。超える値を受けたら接続を切る。

### type=3 config（サーバー → クライアント、接続直後に必ず送る）

```
u16 width, height     画面サイズ（ピクセル）
u16 tile_size         64
u16 tiles_x, tiles_y
u16 reserved = 0
```

クライアントはこれを見てスワップチェーンとタイル管理を作り直す。

### type=0 tile_batch（サーバー → クライアント）

ヘッダに続いてタイルが `tile_count` 個並ぶ。`tile_count` は payload 先頭の u32。

```
u32 tile_count
繰り返し:
  u16 tile_x, tile_y     タイルインデックス
  u32 data_len           圧縮後のバイト数
  u8  data[data_len]     codec=1 なら LZ4 block 圧縮。展開後は必ず生バイト数と一致する
```

キーフレーム（全タイル）も同じ形式で送る。分割してよい。

### type=4 tile_hashes（サーバー → クライアント、5 秒ごと）

```
u32 count            = tiles_x * tiles_y
u32 hash[count]      行優先。現在の画面内容のタイルハッシュ
```

ハッシュ関数は FNV-1a 32bit をタイルの生バイト列に適用する。サーバーとクライアントで同じ実装を使う。

### type=2 resend_req（クライアント → サーバー）

```
u32 count
u16 tile_x, tile_y   × count
```

サーバーは該当タイルを次の tile_batch に含める。`count=0` は全画面の再送要求。

## 同期の流れ

1. クライアントが接続 → サーバーが config → 全タイルの tile_batch（キーフレーム）
2. 以降は変化したタイルだけ tile_batch
3. 5 秒ごとに tile_hashes。クライアントは自分の保持ハッシュと照合し、不一致だけ resend_req
4. アプリ復帰時はクライアントが `count=0` の resend_req を送る

これで取りこぼしが最大 5 秒で自動修復される。定期フルフレーム再送は行わない。

## 未実装（v1 では送らない）

- `type=1 hevc_frame`: フェーズ4 で定義する。
- 入力転送: 別のパケットタイプを後から追加する。
