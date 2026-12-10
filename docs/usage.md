# Vellum 2.0 使い方（起動・接続・操作ガイド）

PC の画面と音声を Meta Quest 3S に低遅延で映す手順です。

## 1. デスクトップアプリから使う（推奨・Win / Mac 共通）

1. `vellum-server` と `vellum-desktop` をビルド（手順は [README.md](../README.md)）。
2. `desktop/src-tauri/target/release/vellum-desktop.exe`（macOS は `vellum-desktop`）を起動。
3. **Monitors** で配信するモニタを 1〜3 枚選択。
4. **Connection** で接続方式を選択:
   - **USB Direct**: Quest 3S を USB 接続し、**Connect Quest** を押すと `adb reverse tcp:9631 tcp:9631` と Quest アプリ起動まで自動実行されます。
   - **Wi-Fi (LAN)**: LAN インターフェースを選んで配信開始すると、Quest 側の **Host Picker** に PC 名（Win / Mac アイコン付き）が自動表示されます。
5. **Streaming** で映像モード（HEVC / Lossless）、ビットレート（既定 50 Mbps）、**System Audio**（48kHz ステレオ音声転送）を設定し、**Start Streaming** をクリック。

> ウィンドウの `×` で閉じるとシステムトレイに常駐します。完全終了はトレイメニューの **Quit** から行えます。

---

## 2. CLI（`vellum-server`）から直接使う場合

```powershell
# モニタ一覧を確認
pc\build\Release\vellum-server.exe --list-monitors

# 2 画面＋音声を USB 経由で配信（既定: HEVC 50Mbps + 静止リファイン + Intra Refresh）
pc\build\Release\vellum-server.exe --capture 0,1 --audio --bind 127.0.0.1

# Wi-Fi (LAN) 経由で配信（LAN 探索応答も自動で有効）
pc\build\Release\vellum-server.exe --capture 0,1 --audio --bind 192.168.x.x

# 可逆タイルモードで配信したい場合
pc\build\Release\vellum-server.exe --capture 0 --video off
```

USB 接続時の Quest 起動コマンド:

```powershell
adb reverse tcp:9631 tcp:9631
adb shell setprop debug.vellum.host 127.0.0.1
adb shell am start -n dev.uta.vellum/android.app.NativeActivity
```

---

## 3. Quest 3S 内での操作

### 画面の移動・ズーム（Immersed 風）
- **片手つかみ**: 画面に向けて **トリガー** または **グリップ（中指）** を握ると画面を自由に移動。そのまま **親指スティック上下** で奥行きを押し引き（0.5〜100m）。
- **両手ズーム＆移動**: 片手でつかんだ状態でもう片方の **トリガー / グリップ** も握る（または両手同時）と両手モードへ移行。
  - **両手を広げる / 近づける**: 画面幅（20°〜180°）をリアルタイムに拡大・縮小
  - **両手を一緒に動かす**: 画面の位置を移動
  - **片手だけ離す**: ジャンプなしで片手つかみへ復帰
- **再センタリング**: 左コントローラー **X ボタン** または Dock の **Center**。

### 下部フローティングドック（自動非表示）
- コントローラーを動かして画面またはモニター下へ向けると表示され、無操作 **3 秒** で自動的に消えます（`Adjust` 展開時は 6 秒）。
- **1 / 2 / 3**: 操作対象の画面を切替
- **Align**: メイン画面を正面（既定 80°）・セカンドを左側（40°）・サードを右側へ同じ円弧距離で整列
- **Center**: 現在の目線正面へ再配置
- **Adjust**: `Curve`（平面〜円筒）・`Size`・`Dist`・`Sharp` の詳細調整
- **Audio**: Quest 側音声のミュート切替
- **Hosts**: Host Picker Card を開いて USB Direct / LAN 上の Win・Mac ホストを切替

### 高度な `adb shell setprop`（デバッグ・検証用）

| プロパティ | 既定 | 内容 |
| --- | --- | --- |
| `debug.vellum.host` | `127.0.0.1` | 接続先ホスト（`none` でオフライン静止画モード） |
| `debug.vellum.port` | `9631` | 接続先 TCP ポート |
| `debug.vellum.angle` | `80` | 画面幅（度、20〜180） |
| `debug.vellum.radius` | `20` | 画面距離（m、0.5〜100） |
| `debug.vellum.video` | `1` | `0` で HEVC 無効化（可逆比較用） |
| `debug.vellum.refresh` | `0` | リフレッシュレート指定（Hz、`0` で最大 120Hz） |
| `debug.vellum.recenter` | `0` | 値を変えると正面へ再配置 |

---

## 4. macOS での初回権限設定

macOS で初回起動すると「画面収録（Screen Recording）」権限の許可ダイアログが表示されます。
**システム設定 → プライバシーとセキュリティ → 画面収録** で Vellum（またはターミナル）を許可してからアプリを再起動してください。
