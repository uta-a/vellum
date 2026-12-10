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
u8  type         0:tile_batch 1:hevc_frame 2:resend_req 3:config 4:tile_hashes 5:ping 6:pong 7:batch_ack 8:client_caps 9:keyframe_req 10:screen_list
u8  codec        0:raw 1:lz4
u16 frame_seq    フレーム連番（ラップする）
u32 payload_len  ヘッダを除くバイト数
u32 screen_id    画面 ID。単一画面なら常に 0。複数画面の交渉が成立すると 0 以外も使う（「複数画面」節）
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

## 複数画面

フェーズ9 で、1 接続の中に複数のモニタ（画面）を screen_id で多重化する。単一画面（screen 0 のみ）
のときの挙動・パケット形式は変えない。

### 交渉

- screen 0 の `config` の `flags` bit1:「サーバーが複数画面を送れる」。旧サーバーはこのビットを立てないので、
  新クライアントにも従来どおり screen 0 だけが届く。
- `client_caps` の `flags` bit1:「クライアントが複数画面を受けられる」、bits 8-15:「クライアントが受けられる
  最大画面数（screen 0 を含めて 1〜3）」。payload は既存の 4 バイトのまま。
- クライアントは config の bit1 が立っているのを見たときだけ、`client_caps` に bit1 と最大画面数を乗せて送る
  （bit0 の HEVC 対応と同じ組み立て方）。
- サーバーは `client_caps` の bit1 を受けるまで screen 0 以外を送らない（旧クライアントは screen_id≠0 の
  パケットを不正として切断するため必須）。

### type=10 screen_list（サーバー → クライアント、接続全体のパケット。ヘッダの screen_id は常に 0）

```
u32 count
繰り返し:
  u32 screen_id
  u8  key_len
  u8[3] reserved = 0
  u8[key_len] key    そのモニタの安定した識別子
```

- `count` はクライアントが `client_caps` で申告した最大画面数以下、かつ 3 以下。違反は切断する。
- `key_len` は 64 以下。違反は切断する。
- `reserved` は前方互換のため受信側では検査しない。

### screen_id の規則

- `screen_id` は接続中に再利用しない（同じ接続の中で、一度使った番号を別のモニタに割り当て直さない）。
- screen 0 は接続中ずっと存在する（`screen_list` から消えることはない）。
- 直近の `screen_list` に載っていない `screen_id` が付いたパケットがサーバーから届いたら、クライアントは切断する。
- 削除済みの `screen_id` 宛てに届いた `batch_ack` などは、サーバーは黙って捨てる（切断しない）。
  削除の通知（新しい `screen_list`）と、その画面あてに送信中だったパケットとの間に順序のずれがありうるため。

### 画面ごとのパケットと接続全体のパケット

- 画面ごと（ヘッダの `screen_id` で多重化する）: `config`、`tile_batch`、`tile_hashes`、`hevc_frame`、
  `batch_ack`、`client_caps` の bit0（HEVC 対応）、`keyframe_req`、`resend_req`。
- 接続全体（ヘッダの `screen_id` は常に 0）: `ping`/`pong`、`client_caps` の bit1（複数画面対応）、
  `screen_list`。

### 追加・削除の順序

- 追加: `screen_list`（追加後の全画面の構成）→ 追加した画面の `config` → その画面の `tile_batch` /
  `hevc_frame`。
- 削除: その画面の送信を止めてから `screen_list`（削除後の構成）を送る。

### 画面ごとの流量制御

`tile_batch`/`batch_ack` の「未確認の tile_batch が 2 フレーム分以上残っている間は送らない」という
流量制御（本書冒頭の batch_ack の節）は画面ごとに独立して数える。ある画面の詰まりが他の画面の
送信を止めない。

### 互換性（新旧の組み合わせ）

- 旧クライアント + 旧サーバー: 従来どおり screen 0 のみ。
- 旧クライアント + 新サーバー: サーバーは `client_caps` の bit1 を受け取れないので、screen 0 以外を送らない。
- 新クライアント + 旧サーバー: config の bit1 が立たないので、クライアントは `client_caps` に bit1 を乗せない。
  サーバーは `screen_list` を送らず、screen 0 のみで従来どおり動く。
- 新クライアント + 新サーバー: 上の交渉が成立し、複数画面を送受信する。

どの組み合わせでも切断は起きない。

### 信頼境界の追記

`screen_list` の `key` はサーバー側のモニタの安定識別子で、多くの場合モニタ名などの情報を含む。
LAN 探索の返事（コンピューター名）と同様、LAN 上の第三者に見える情報が増える。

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
- `screen_id` が 0 以外のパケットは不正として切断する。ただし複数画面の交渉が成立した後は、直近の
  `screen_list` に載っている `screen_id` のパケットは受け付ける（「複数画面」節）。

## LAN 探索

Quest が USB なしで PC のサーバーを見つけるための UDP のやりとり。QVDP 本体（TCP）とは別の
小さな形式で、リトルエンディアン。

- PC は、TCP の待ち受けアドレスがループバック以外（`--bind 192.168.x.x`、GUI の Wi-Fi）のときだけ、
  同じアドレスの UDP 9631 で問い合わせを待つ。TCP のポートを変えても探索のポートは 9631 のまま。
  ループバック（USB の既定）では待ち受けない。
- Quest は `debug.vellum.host` の明示値が無く、まだつながっていない間、2 秒ごとに問い合わせを
  `255.255.255.255` と、上がっている IPv4 インターフェース（プライベート範囲のサブネット）の
  ブロードキャストアドレスの UDP 9631 へ送る。セッションの停止・一時停止中は送らない。
- PC は問い合わせの送り元（IP とポート）へユニキャストで返事を返す。Quest は返事の送り元 IP と、
  返事に載った TCP ポートへつなぐ（ペイロードにアドレスは入れない）。

### request（Quest → ブロードキャスト、12 バイト固定）

```
u32 magic     = 'QVDD' (0x44445651)
u8  version   = 1
u8  type      = 1 (request)
u16 reserved  = 0
u32 nonce     問い合わせごとに変える乱数
```

### response（PC → 問い合わせの送り元、16 + name_len バイト）

```
u32 magic     = 'QVDD' (0x44445651)
u8  version   = 1
u8  type      = 2 (response)
u16 tcp_port  QVDP の TCP ポート（1〜65535）
u32 nonce     request と同じ値
u8  name_len  0〜32
u8[3] reserved = 0
u8[name_len] name   サーバー名（PC のコンピューター名、UTF-8。32 バイトを超えるぶんは文字の途中で切らずに落とす）
```

受け手は長さ（request は 12 バイトちょうど、response は `16 + name_len` ちょうど）・magic・version・
type を確かめ、合わないものは黙って捨てる。Quest は nonce が直前の問い合わせと違う返事、
`tcp_port` が 0 の返事も捨てる。

### 決めごと

- 両側とも、送り元がプライベート範囲（10/8、172.16/12、192.168/16）のものだけを受け取る。
- PC は同じ送り元 IP への返事を 1 秒に 4 回までにする（覚えておく送り元は 256 個まで。あふれたら返事しない）。
- Quest は探索中も、保存値（無ければ `127.0.0.1:9631`、USB）への接続を試し続ける。返事が来たら
  その接続先へ切り替え、つながったら `connection.txt` に保存する（PC の IP が変わっても次から自動で直る）。
  切り替えてから 6 秒つながらなければ保存値に戻り、その接続先の返事は 30 秒無視する。
  どちらかにつながれば探索を止め、切断されたら再開する。
- ルーターが 2 段などでブロードキャストが PC に届かない環境では見つからない。その場合は従来どおり
  `debug.vellum.host` で接続先を指定する（一度つながれば保存される）。

## 信頼境界

QVDP は平文で、認証も暗号化も行わない。**信頼できる LAN 内でのみ使う。**
接続先に到達できる相手は、Quest の表示内容を完全に制御できる。
外出先から使う場合は Tailscale などでリンク自体を保護すること。

LAN 探索の返事も認証されない。同じ LAN の第三者は偽の返事で Quest を自分のサーバーへつながせ、
別の画面を映させることができる（その接続先は保存もされる）。PC の画面が漏れるわけではないが、
Quest に映っているものが自分の PC の画面だとは限らない。確実に自分の PC へつなぐには
`debug.vellum.host` で接続先を明示する（明示値があるときは探索しない）。PC 側は、LAN に待ち受けている
間は問い合わせてきた相手に自分の存在（コンピューター名と TCP ポート）を知らせることになる。

`hevc_frame` の payload はハードウェアデコーダに渡す信頼できない入力である。クライアントは
`payload_len`・`width`/`height`（config との一致）・`video_codec` を検証し、不正な値を受けたら切断する。
デコーダがエラーを返した場合はデコーダをリセットし keyframe_req を送って復旧を試みる
（keyframe_req には既定の 1 秒 1 回の上限があり、それ以上は連鎖的に送らない）。

## 音声転送（フェーズ 10）

システム音声を 48kHz ステレオ PCM 16bit little-endian（約 1.54Mbps、10ms チャンク）で送る。

### type=11 audio_frame（サーバー → クライアント、接続全体、screen_id=0）

ヘッダは `codec=0`。

```
u8  audio_codec       1: PCM16LE
u8  channels          1 (mono) または 2 (stereo)
u16 reserved = 0
u32 sample_rate       48000（8000〜192000）
u8  pcm[payload_len-8] インターリーブ PCM16LE（channels*2 の倍数バイト）
```

旧クライアントは未知のパケットタイプとして読み飛ばすため後方互換を保つ。

## 未実装（v1 では送らない）

- 入力転送: 別のパケットタイプを後から追加する。
