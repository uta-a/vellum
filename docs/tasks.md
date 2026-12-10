# タスク一覧

設計書「Quest 3S 仮想モニタアプリ 設計書」（2026-09-17）の実装フェーズを分解したもの。
`[x]` は完了、`[-]` は不要になったもの。

## フェーズ 0: 環境構築

- [x] Android Studio 導入、SDK Platform 34 / NDK 27.2.12479018 / CMake 3.22.1 を追加
- [x] Gradle 用 JDK を Android Studio 同梱の JBR 21 に設定
- [x] `quest\gradlew.bat assembleDebug` が通ることを確認
- [x] Quest 3S に `adb install` できることを確認
- [ ] ルーターの 6GHz 対応状況を確認

## フェーズ 1: 静止画をレイヤーに出す

完了条件: 1280×800 のエディタのスクリーンショットが常用できる品質で読めること。実測 ppd、SSAA の効果の有無、最適な `centralAngle` が確定していること。

### 実装

- [x] リポジトリ初期化
- [x] Khronos OpenXR ローダーによる初期化と拡張確認（cylinder / layer_settings / maxSwapchainImage をログ出力）
- [x] PNG をシリンダーレイヤーに表示（未対応時は quad にフォールバック）
- [x] `adb setprop debug.vellum.*` による角度・距離・sRGB・品質フラグ・画像の実行時切替
- [x] コントローラー A/B で画像切替
- [x] テスト画像生成スクリプト（ppd パターン、フォント段、比較セット A/B/C/D）
- [x] README.md（ビルド・デプロイ・テスト画像の手順）

### 実機確認

- [x] 起動ログで拡張対応と `maxSwapchainImageWidth/Height` を記録
- [x] テストパターンの上下左右の向きが正しい（左上に赤、右上に緑）
- [x] A/B ボタンが touch_controller プロファイルで反応する
- [x] アプリから `debug.vellum.*` が読める（読めなければ別の調整手段に変更）
- [x] 画像切替時のフレーム落ちが許容範囲か（A/B 切替で問題なし）

### 比較・測定

- [x] 実際の VS Code 画面を 1280×800 等倍で切り出して表示し、常用できる品質で読めることを確認
- [x] ppd パターンで実効 ppd を測定
- [x] 1280×800 ネイティブ（A）と 2560×1600 を linear 空間で 2:1 縮小（B）を比較
- [-] 1920×1080 非整数縮小（C）の劣化を確認（縮小しない構成に決まったため不要）
- [-] linear 空間縮小（B）と sRGB 空間縮小（D）を比較（同上）
- [x] `GL_SRGB8_ALPHA8` と `GL_RGBA8` のガンマ差を確認
- [x] 品質フラグ 0 / SHARPENING / SUPER_SAMPLING / 両方 を比較
- [x] `centralAngle` を 50 / 60 / 64 / 75 / 90° で比較（60° では HMD 側で約 1.07 倍縮小になる点に注意）
- [-] cylinder と quad を比較（cylinder で要件を満たしたため保留）
- [x] 結果を `docs/phase1-results.md` に記録し、設計書の前提値を更新

## フェーズ 2: 差分転送を通す

完了条件: 画面全体が破綻せず更新され続けること。実測帯域が見積りの範囲内であること。

- [x] 設計書の不整合を解消: 「5 秒ごとのハッシュ同期」と「5 秒ごとのフルフレーム再送」をどちらかに統一
- [x] プロトコルヘッダに画面 ID 用の予約フィールドを追加（マルチモニタの余地）
- [x] PC 側テストサーバー（`pc/`）: 固定の連番画像を 64×64 タイルに分割して差分送信
- [x] パケット形式（QVDP ヘッダ、tile_batch / resend_req / config / tile_hashes）の実装
- [x] TCP 接続と再接続処理
- [x] LZ4 圧縮・展開
- [x] Quest 側受信スレッドと保留タイルキュー
- [x] タイル単位の `glTexSubImage2D` 更新
- [x] swapchain イメージごとの差分世代管理
- [x] ハッシュ同期と不一致タイルの再要求
- [x] 接続確立時・アプリ復帰時のフルフレーム送信（必要なら複数フレームに分割）
- [x] Wi-Fi 経由で接続（2 段ルーター越しに Quest → PC の TCP が通る。GUI の Wi-Fi、Quest 側の接続先の保存、LAN 探索を追加。スターレイルの戦闘画面でも問題なし）
- [x] 静止 / タイピング / フルフレームの実測帯域を記録（USB 経由。`docs/phase2-results.md`）

## フェーズ 3: 実キャプチャの接続

完了条件: 実際のデスクトップが Quest 上で操作できること。

- [x] 仮想ディスプレイドライバ（VirtualDrivers/Virtual-Display-Driver、最新版）を導入し、120Hz の仮想モニタを 1 枚追加（手順は usage.md 2c）
- [x] 仮想モニタの解像度を決める（2560×1440 のまま使う。`docs/phase3-results.md`）
- [x] `Windows.Graphics.Capture` によるキャプチャ（既存モニタで確認。モニタ切断・デバイス消失からの復帰あり）
- [-] GPU タイルハッシュのコンピュートシェーダ（CPU での差分検出で十分速いため見送り。読み戻し 1920×1080 で約 1.7ms）
- [-] 変化タイルのみの読み戻し（既定の動画モードでは読み戻し自体をしなくなったため不要。フェーズ 5）
- [x] 変化なしで tile_batch を止める（変化タイル 0 の時点で止まる。tile_hashes は継続）
- [x] ClearType 無効化などの OS 側設定（手順を usage.md 2c に記載。設定は手動）
- [x] 遅延の計測と削減（ping/pong、イベント駆動送信、流量制御、120Hz。動画モードで受信から表示まで平均 23ms）
- [ ] Tailscale 経由のリモート起動・制御チャネル

## フェーズ 4: HEVC フォールバック（必要性を見て判断）

完了条件: 動画再生とウィンドウドラッグが実用的な滑らかさで動くこと。

### 段階0: 基準計測・仕様

- [x] 崩壊するシナリオ（変化率が高い画面）で可逆差分のみの実測を取り、基準値として記録（`docs/phase4-results.md`）
- [x] QVDP に動画モード（hevc_frame / client_caps / keyframe_req、config の flags、同期規則）を定義（`docs/protocol.md`）

### 段階1: HEVC 動画モードの実装

- [x] AMF HEVC エンコーダ統合
- [x] HEVC Annex-B ユーティリティ（アクセスユニット分割、IDR 判定）
- [x] burst シナリオ（変化率が高い画面を想定した合成テスト）
- [x] PC 側 `--video hevc` オプション
- [x] Quest 側 MediaCodec デコーダ + SurfaceTexture
- [x] Quest 側の hevc_frame 受信配線（client_caps 送信、keyframe_req、batch_ack）
- [x] デコード結果の描画（SurfaceTexture からレイヤーへ）
- [x] 実機計測（Quest の動画 107fps、受信から表示まで平均 23ms。文字の読みやすさは可逆と同等だったため、既定を動画にした）

### 段階2・3: 経路切替とちらつき対策

- [-] 可逆差分 ⇔ 動画の自動切替（動画でも文字の読みやすさが変わらず、既定を動画にしたため不要）

## フェーズ 5: 遅延と負荷の削減

- [x] GPU 内で完結するエンコード（キャプチャしたテクスチャを CPU に読み戻さず AMF に渡す）

## フェーズ 6: Windows の GUI アプリ

C++ Win32 で作り、サーバーのコードを取り込んで 1 つの exe にする（追加のランタイムなし）。
コマンドライン版の vellum-server は残す。

- [x] サーバー処理（RunSession）を GUI から呼べるライブラリに切り出す（開始・停止・統計の取得）
- [x] 開始/停止ボタンとモニタ選択
- [x] Quest 接続の自動化（adb reverse・アプリ起動・接続先の設定と、終了時の後片付けをボタン 1 つで）
- [x] 状態と統計の表示（接続状態、動画/可逆、fps、遅延、通信量）
- [x] 設定の保存（動画/可逆、ビットレート、モニタ）とタスクトレイ常駐
- [x] README と usage.md に GUI の使い方を書く

## フェーズ 7: Quest 側の最低限の UI（自分用）

- [x] 接続状態の表示（未接続・接続中・エラーをレイヤーの端に小さく出す）
- [x] コントローラーで正面に出し直す（setprop の recenter を使わずに）

## フェーズ 8: Quest 側の画面操作 UI

フェーズ 3 の残り（仮想ディスプレイ）で画面構成が固まってから着手する。setprop に頼らず、
ヘッドセットの中だけで配置と見え方を調整できるようにする。

- [x] コントローラーのレイで画面をつかみ、位置・向き・距離を自由に動かす
- [x] 画面の上に操作バーを出し、スライドバーで丸まり具合（シリンダーの中心角・半径、平面の quad との切替）を変える
- [x] 調整した配置と見え方を Quest 側に保存し、次の起動で復元する
- [x] 操作バーの表示・非表示の切替（普段は隠す）

## フェーズ 9: マルチモニタ

仮想モニタを最大 3 枚使い、Quest の中で画面ごとに配置する。設計は `docs/phase9-design.md`。

- [ ] S0 実測: 仮想モニタ 2〜3 枚で AMF の同時セッション数、Quest の同時デコーダ数、USB 帯域を測る
- [x] S1 PC のサーバーを画面単位（SessionScreen）に分割する（N=1、プロトコルは不変）
- [x] S2 プロトコル: screen_list・交渉・画面ごとの流量制御を docs/protocol.md と両側の解析に入れる
- [x] S3 PC で複数画面を送る（CLI `--capture 1,2`）
- [x] S4 Quest で複数画面を表示する（最大 3 画面の同時デコード・描画、Arc 自動整列）
- [x] S5 画面ごとの配置の保存と、操作の対象の切り替え（画面ごと保存キー、Dock 画面ピル）
- [x] S6 GUI で送るモニタを複数選べるようにする（Tauri v2 デスクトップ UI）
- [ ] S7 モニタの抜き差し・選択の変更に追従する

## フェーズ 10: オーディオの転送

PC で鳴っている音を Quest で鳴らす。映像とのずれを小さく保つ。

- [x] 方式を決める（48kHz / 16-bit PCM ステレオ 20ms チャンク、低遅延優先）
- [x] QVDP に音声パケットを追加する（`type=11 audio_frame` を `docs/protocol.md` に定義、未知タイプ無視で後方互換）
- [x] PC 側: WASAPI ループバック（Windows）および ScreenCaptureKit 音声キャプチャ（macOS）を実装
- [x] Quest 側: AAudio の低遅延モード + ロックフリーリングバッファで再生
- [ ] 映像とのずれを測って合わせる（実機で A/V 同期オフセットを計測）
- [x] GUI と Quest 側の操作バーに音声のオン/オフ（ミュート）を追加する

## フェーズ 11: Vellum 2.0 クロスプラットフォーム & UI 全面再設計

設計は `docs/cross-platform-design.md` と `docs/redesign-spec.md`。

- [x] エンジン層の OS 分離（`pc/src/platform/{win,mac}/`、HVCC → Annex-B 変換、NDJSON IPC `--ipc`）
- [x] クロスプラットフォームデスクトップ UI（`desktop/` Tauri v2 + React + TypeScript、Windows / macOS 共通）
- [x] Quest 3S 空間 UI v2.0（Host Picker Card + Unified Floating Dock、英語＋アイコン中心）
- [x] macOS ネイティブ層実装（POSIX ソケット、ScreenCaptureKit 映像/音声、VideoToolbox HEVC、GitHub Actions macOS CI）
- [ ] macOS 実機検証（画面収録権限、ScreenCaptureKit / VideoToolbox 動作・遅延計測、Apple Silicon 配布バンドル）

## 将来拡張（未着手・スコープ外）

- [ ] Quest 側の AV1 デコード対応を MediaCodec で確認
- [ ] 圧縮率の低いタイルだけ HEVC に回す細粒度切替の検討
- [ ] コントローラー入力の PC 転送
- [ ] パススルーでのキーボード表示
