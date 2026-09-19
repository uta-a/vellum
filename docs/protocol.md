# QVDP（vellum 転送プロトコル）v1

PC 側サーバーと Quest 側クライアントの間の映像転送。TCP、リトルエンディアン。
可逆差分を主経路とし、欠落があると累積的に破綻するため TCP に任せる。

## 画面とタイル

- 画面サイズは `config` で通知する。初期構成は 1280×800。
- タイルは 64×64 を推奨。サイズは `config` で通知し、クライアントは 8〜256 を受け付ける。タイル座標はピクセルではなくタイル単位のインデックス。
- 端のタイルは切り詰める。1280×800 なら 20 列 × 13 行 = 260 タイル、最下段の 20 枚は高さ 32px。
- ピクセル形式は BGRA8（PC 側キャプチャのまま）。1 タイルの生バイト数は `width*height*4`。

## パケット

すべてのパケットは 16 バイトのヘッダで始まる。

```
u32 magic        = 'QVDP' (0x50445651)
u8  type         0:tile_batch 1:hevc_frame 2:resend_req 3:config 4:tile_hashes 5:ping 6:pong 7:batch_ack 8:client_caps 9:keyframe_req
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
u16 flags             bit0: サーバーが hevc_frame を送れる
```

クライアントはこれを見てスワップチェーンとタイル管理を作り直す。

接続中でも、キャプチャ対象の解像度が変わったときはサーバーが config を送り直し、続けて全タイルを送る。
クライアントは内容が同じ config を無視し、違えば作り直して保留中のタイルを捨てる。
この同一判定に `flags` は含めない（画面構成が同じかどうかだけを見る）。
config の変わり目に届いた resend_req が新しいタイル構成で範囲外なら、サーバーはそれを捨てる。

画面サイズの上限は 1 辺 8192px、かつ総ピクセル数 16M（16,777,216）。サーバーはこれを超える config を送らない。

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

### type=5 ping（サーバー → クライアント、1 秒ごと）/ type=6 pong（クライアント → サーバー）

遅延の計測用。

```
u64 server_time_us   サーバーの単調増加クロック（マイクロ秒）
```

クライアントは ping を受けたら、payload をそのまま返す pong を直ちに送る（受信スレッドで返し、描画を待たない）。
サーバーは往復時間（RTT）を統計に出す。payload_len は常に 8。codec=0、screen_id=0。

TCP 上で順に処理するため、ping より先に届いた tile_batch の展開が終わるまで pong は返らない。
大きな画面変化の直後の RTT にはクライアントの処理時間が含まれる。

### type=7 batch_ack（クライアント → サーバー）

流量制御用。クライアントは tile_batch を 1 パケット受信し終えるたびに、受信スレッドで直ちに返す。

```
u16 frame_seq        受信した tile_batch のヘッダの frame_seq
u16 reserved = 0
```

payload_len は常に 4。codec=0、screen_id=0。ヘッダの frame_seq は 0 を送り、サーバーは見ない
（照合には payload の frame_seq を使う）。reserved は前方互換のため受信側では検査しない。

サーバーは送った tile_batch を送信順に記録し、batch_ack を受けるたびに先頭から 1 つ取り除く
（TCP なので順序は保たれる。frame_seq が先頭と一致しなければ仕様違反として切断する）。
未確認の tile_batch が **2 フレーム分以上** 残っている間は新しいフレームの tile_batch を送らない。
その間に変わったタイルは送らずに溜め、確認が追いついたら最新の内容だけをまとめて送る。
帯域が足りないときは途中のフレームが飛ぶが、遅れは往復 2 フレーム分で頭打ちになる。
tile_hashes、config、ping はこの制限を受けない。

クライアントは hevc_frame を受けたときも同じ batch_ack を返す。デコーダへ入力を渡した直後に返し、
デコード完了は待たない。tile_batch と hevc_frame は同じ記録に積まれ、「未確認 2 フレーム分」は
両方を合わせて数える。

## 動画モード

QVDP は主経路として可逆差分（tile_batch）を使うが、フェーズ4 で HEVC 圧縮の動画モードを追加する。
サーバーとクライアントは `config` の `flags` と `client_caps` で対応状況を交渉してから使う。

### type=1 hevc_frame（サーバー → クライアント）

ヘッダは `codec=0`。1 パケット = 1 フレーム（HEVC Annex-B の 1 アクセスユニット）。

```
u8  video_codec        1: HEVC Annex-B（それ以外を受けたら切断）
u8  flags               bit0: IDR（IDR には VPS/SPS/PPS を含む）
u16 reserved = 0
u16 width, height       config と一致しなければ切断
u8  data[payload_len-8] HEVC Annex-B のアクセスユニット（1 バイト以上）
```

`payload_len` の上限は既存と同じ 32MiB。

### type=8 client_caps（クライアント → サーバー）

```
u32 flags   bit0: HEVC をデコードできる
```

payload_len は常に 4。codec=0、screen_id=0。
クライアントは config の `flags` bit0（サーバーが hevc_frame を送れる）が立っているのを見たときだけ送る。
デコード能力が変わったら（デコーダ故障で 0 になるなど）送り直す。
サーバーは client_caps の bit0 が立った状態を受け取っていない間、動画を送らない。
config の `flags` bit0 を立てていないサーバーが client_caps を受けても、互換性のため無視する（切断しない）。

### type=9 keyframe_req（クライアント → サーバー）

payload_len=0。次の hevc_frame を IDR にしてほしいという要求。

サーバーは次のエンコードまでに届いた要求を 1 回にまとめる。クライアントはこれを 1 秒に 1 回までしか送らない。

### 同期規則

- 接続直後、config の `flags` bit0 を立てたサーバーは、可逆キーフレームを送る前に client_caps を最大 1 秒待つ。bit0=1 が届いたら可逆キーフレームを送らず、最初の hevc_frame（IDR）から始める。bit0=0 が届くか期限を過ぎたら（旧クライアント）、従来どおり可逆キーフレーム（全タイルの tile_batch）を送る。`flags` bit0 を立てないサーバーは待たずに可逆キーフレームを送る。
- 動画モードに入るときの最初の hevc_frame は IDR にする。config を送り直した後、keyframe_req を受けた後も同様に IDR にする。
- 動画モード中は tile_batch も tile_hashes も送らない（ping は続ける）。
- 動画モード中に resend_req を受けたら、`count=0`（全画面要求）は次の hevc_frame を IDR にすることとして扱う。個別タイルを指定した resend_req は捨てる。
- 動画モードから可逆に戻るときは、全タイルを tile_batch で送る（リファイン。複数フレームに分けてよい）。tile_hashes はリファインを送り切ってから再開する。クライアントはリファインの全タイルがそろうまで、最後の動画フレームを表示し続けてよい。
- クライアントは IDR 待ちの間（接続直後、config 変更後、デコーダをリセットした後、keyframe_req を送った後）に IDR 以外の hevc_frame を受けたら、それを捨てて keyframe_req を送る。

### 互換性

`flags` と `client_caps` による交渉だけで動画モードへの合意が成立するため、旧クライアント＋新サーバー、
新クライアント＋旧サーバーのどちらの組み合わせでも切断は起きず、常に可逆差分（tile_batch）のみで動作する。

### 色空間

エンコーダは BT.709 limited range で符号化し、SPS の VUI（video usability information）に色情報
（colour_primaries / transfer_characteristics / matrix_coeffs / video_full_range_flag）を書く。

## 同期の流れ

1. クライアントが接続 → サーバーが config → 全タイルの tile_batch（キーフレーム）
2. 以降は変化したタイルだけ tile_batch
3. 5 秒ごとに tile_hashes。クライアントは自分の保持ハッシュと照合し、不一致だけ resend_req
4. アプリ復帰時はクライアントが `count=0` の resend_req を送る

これで取りこぼしが最大 5 秒で自動修復される。定期フルフレーム再送は行わない。

### 生存確認

サーバーは画面が静止していて tile_batch を止めている間も、5 秒ごとの tile_hashes は送り続ける。
クライアントは 15 秒間 1 バイトも受信しなければ接続が死んだとみなして切断・再接続する。

### クライアント側の決めごと

- 不一致タイルが全体の半数を超えたときは、個別列挙をやめて `count=0`（全画面再送）を送ってよい。
- `frame_seq` を順序の判断には使わない（TCP なので順序は保証される）。batch_ack では受信した tile_batch の値をそのまま返す。
- `screen_id` が 0 以外のパケットは不正として切断する。

## 信頼境界

QVDP は平文で、認証も暗号化も行わない。**信頼できる LAN 内でのみ使う。**
接続先に到達できる相手は、Quest の表示内容を完全に制御できる。
外出先から使う場合は Tailscale などでリンク自体を保護すること。

`hevc_frame` の payload はハードウェアデコーダに渡す信頼できない入力である。クライアントは
`payload_len`・`width`/`height`（config との一致）・`video_codec` を検証し、不正な値を受けたら切断する。
デコーダがエラーを返した場合はデコーダをリセットし keyframe_req を送って復旧を試みる
（keyframe_req には既定の 1 秒 1 回の上限があり、それ以上は連鎖的に送らない）。

## 未実装（v1 では送らない）

- 入力転送: 別のパケットタイプを後から追加する。
