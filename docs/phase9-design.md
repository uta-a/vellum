# フェーズ 9: マルチモニタの設計

2026-09-20 決定。仮想モニタを複数枚使い、Quest の中で画面ごとに配置する。

## 決定事項（ユーザー確認済み）

- 送り方: TCP は 1 本のまま、ヘッダの screen_id で多重化する。流量制御（batch_ack、未確認 2 フレーム）は画面ごと
- 画面の配置の保存キー: PC のモニタごとの安定した識別子（key）。今の layout.txt は screen 0 に引き継ぐ
- 同時に送る画面数の上限: 3
- screen 0 のモニタが外れたとき: その画面だけ更新を止めて同じモニタが戻るのを待ち、他の画面は送り続ける
- ビットレートは画面ごとに 50Mbps から始め、実測で見直す
- 追加の画面も可逆モードを許す（画面ごとの状態をまとめるだけで済むため）

## プロトコル（docs/protocol.md に「複数画面」節を追加）

- 交渉: screen 0 の config の flags bit1 =「サーバーが複数画面を送れる」。client_caps の bit1 =「複数画面を受けられる」、
  bits 8-15 =「受けられる最大画面数」（payload は 4 バイトのまま）。サーバーは bit1 を受けるまで screen 0 以外を送らない
  （旧クライアントは screen_id≠0 で切断するため必須）。旧サーバーは bit1 を立てないので新クライアントには screen 0 だけ届く
- type=10 screen_list: `u32 count` + 画面ごとに `{u32 screen_id; u8 key_len; u8[3] reserved; u8 key[key_len]}`。
  count はクライアントが申告した最大画面数以下、key_len は 64 以下。違反は切断
- screen_id は接続中に再利用しない。screen 0 は接続中ずっと存在する
- 順序: screen_list → その画面の config → その画面の tile_batch / hevc_frame。削除はその画面の送信を止めてから screen_list
- 削除済みの screen_id 宛ての batch_ack などは捨てる（切断しない）。一覧にない screen_id がサーバーから来たら切断
- 画面ごと: config、tile 系、hevc_frame、batch_ack、client_caps の bit0、keyframe_req、resend_req（ヘッダの screen_id）。
  接続全体: ping/pong、client_caps の bit1（screen_id=0 で送る）
- つかえの抑制: 1 パケットを書き終えるまで送信を排他。複数画面の IDR を同じ時期に出さない（接続直後は画面を順に開始）
- 信頼境界: screen_list と key は信頼できない入力。key にモニタ名が載るので LAN で漏れる情報が増える

## PC 側

- SessionScreen（画面ごと）: FrameSource、D3D11 デバイス、VideoEncoder、TileGrid、画面の状態、スレッド 1 本。
  今の RunSession の本体を移す。単一画面も N=1 の同じ経路で動かす
- ServerRunner: listen/accept、LAN 探索、全体の統計、SessionScreen の生成・破棄
- Server: ソケット、受信スレッド、送信の排他。画面ごとの状態（BatchAckTracker、再送要求、caps、keyframe 要求、grid、wake）は
  ScreenChannel として screen_id の map に持つ
- AMF の同時セッション数は決め打ちしない。VideoEncoder::Init が失敗した画面だけ可逆に落とす
- モニタの key: DisplayConfigGetDeviceInfo の monitorDevicePath（`\\.\DISPLAYn` は再起動で変わる）
- CLI: `--capture 1,2`（先頭が screen 0、書いた順に screen_id）。GUI はモニタ一覧を複数選択に

## Quest 側

- NetClient: 画面ごとの状態を NetScreen にまとめる（config、タイルのハッシュ、保留キュー、VideoSync、デコーダ、caps の送信状態）。
  受信スレッドは 1 本のまま
- デコーダ: 画面ごとに VideoDecoderState。初期化に失敗した画面は client_caps の bit0=0 で可逆に
- レイヤー: 画面数 N + 操作バー・HUD・カーソル 2 枚。上限は min(3, maxLayerCount-4, デコーダの上限)
- 配置の保存: `layouts/<FNV-1a(key)>.txt`（形式は SerializeLayout/ParseLayout のまま）。screen 0 はそのファイルが無ければ layout.txt を読む
- 操作の対象: トリガーを押した瞬間にレイが最も近くで当たった画面。つかみ・スライドバー操作中は固定。操作バーは対象の画面、HUD は screen 0
- 新しい画面の初期配置: 右端の画面から yaw を（両画面の angleDeg の半分ずつ + 2 度）回した位置。距離・丸まり・大きさは screen 0 と同じ

## 段階

- S0 実測: 仮想モニタ 2〜3 枚で AMF の同時セッション数、Quest で同時に動くデコーダ数、USB 帯域を測り、docs に記録
- S1 PC の分割（N=1、プロトコル不変）: 既存テストが通り、実機で可逆・動画・解像度変更・再接続が変わらない
- S2 プロトコル: protocol.md と両側の解析・検証。ホストテスト（screen_list の境界、caps bit1 無しで screen 0 だけ、削除済み id の ack を捨てる）
- S3 PC で複数画面を送る: 旧 Quest ビルドに `--capture 1,2` で screen 0 だけ映る（回帰）
- S4 Quest で複数画面を表示（固定の横並び）: 2 画面が映る。新クライアント + 旧サーバーで今どおり
- S5 画面ごとの配置の保存と操作対象の切替: ScreenLayout 周りのホストテスト
- S6 GUI の複数選択
- S7 動的な追加・削除: 抜き差しを繰り返しても切断せず、デコーダとレイヤーが漏れない

## リスク

- 帯域: 50Mbps × 3 = 150Mbps。USB（約 296Mbps）は可、Wi-Fi は要実測
- 遅延: 他の画面の IDR によるつかえ
- デコーダ数と発熱
- S1 のリファクタによる単一画面の回帰
- 可逆モードのメモリ（1 画面最大 64MB のテクスチャ × 画面数）
