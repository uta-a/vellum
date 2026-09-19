# vellum

Quest 3S を PC の作業用ディスプレイとして使うネイティブ OpenXR アプリ。文字の可読性を最優先にし、
PC 側で生成した専用の仮想ディスプレイを、コンポジションレイヤーに等倍で表示する。

現在はフェーズ3（実際のデスクトップをキャプチャして Quest に送る）の途中。
**起動手順とコマンドは `docs/usage.md`**。測定結果は `docs/phase1-results.md` / `docs/phase2-results.md`、
フェーズごとのタスクは `docs/tasks.md`、転送プロトコルは `docs/protocol.md`。

## 構成

- `quest/` — Quest 側アプリ（C++ / OpenXR / GLES、NativeActivity）
- `pc/` — PC 側サーバー `vellum-server`（C++ / Windows.Graphics.Capture。QVDP で画面を送る）
- `tools/` — 可読性比較用のテスト画像生成と転送スクリプト
- `docs/` — タスク一覧と測定結果

## 必要なもの

- Android SDK（Platform 34、Build-Tools 34、Platform-Tools）
- NDK 27.2.12479018、CMake 3.22.1
- JDK 21（Gradle 実行用。JDK 25 では動かない）
- 開発者モードを有効にした Quest 3S
- Python 3.10+（テスト画像生成。numpy と Pillow が必要）

`quest/local.properties` に SDK の場所を書く（git 管理外）。

```
sdk.dir=C:/Users/<user>/AppData/Local/Android/Sdk
```

## ビルドとインストール

```
set JAVA_HOME=C:\Program Files\Microsoft\jdk-21.0.11.10-hotspot
cd quest
gradlew.bat assembleDebug
adb install -r app\build\outputs\apk\debug\app-debug.apk
adb shell am start -n dev.uta.vellum/android.app.NativeActivity
```

ログ:

```
adb logcat -s vellum
```

## テスト画像

生成（`tools/out/` に出力）:

```
cd tools
python make_test_images.py patterns
```

- `P1_lines` — 1/2/3px のラインペア、1px チェッカー、グレー階調（ガンマ確認用）
- `P2_ruler` — 目盛りと、周期 2〜6px の縞（実効解像度の測定用）
- `P3_fonts` — 8〜20px の等幅フォントと日本語フォント
- `_ssaa` 付き — 2 倍で描いて linear 空間で 2:1 縮小したもの

スクリーンショットからの比較セット:

```
python make_test_images.py compare --native A.png --hidpi B.png [--fhd C.png]
```

Quest への転送（転送後にアプリを再起動する）:

```
.\push_images.ps1 [-Clean]
```

画像は起動時にのみ読み込まれる。`/sdcard/Android/data/dev.uta.vellum/files/images/` に置く。

## 実行時の操作

コントローラーの A / B で画像を切り替える。左コントローラーの X ボタンで、`debug.vellum.recenter` と
同じ再センタリング（今向いている方向に画面を出し直す）を setprop なしで行える。その他は
`adb shell setprop` で変更し、500ms 以内に反映される。

メインの画面の下に、接続状態を示す小さな帯（静止画モード / 接続中（host:port） / 受信中 /
エラー（直近の切断理由））が出る。受信中は 3 秒経つと見る邪魔にならないよう消え、状態が変わると
再び表示される。

画面はコントローラーでも動かせる（左右どちらでもよい）。

- つかむ: レイを画面に当ててトリガーを押している間、画面がコントローラーに追従する（画面は傾かない）。
  つかんだまま親指スティックを前後に倒すと、レイの方向に遠ざける・引き寄せる（0.5〜100m）。
- 操作バー: レイが画面か操作バーに当たっている間、画面の上に出る（外れて 3 秒で消える）。
  丸まり具合（0 で平面〜1 で視聴者中心の円筒）・大きさ（見た目の幅 20〜180 度）・距離（0.5〜100m）の
  スライドバーはトリガーを押したままドラッグ、シャープニングのスイッチは押すと切り替わる。
- レイの当たり位置には小さな点が出る。X ボタンの再センタリングは、今の距離・大きさ・丸まり具合のまま
  正面に出し直す。

配置と見え方は変更から 1 秒後とアプリの一時停止時にアプリ内部の `layout.txt` へ保存され、次の起動で
復元される（保存が無ければ下の setprop の値で正面に出す）。`angle` / `radius` / `quad` / `flags` の bit0 は、
起動後に値を変えたときだけ保存された配置へ上書き反映される。

| プロパティ | 既定 | 内容 |
| --- | --- | --- |
| `debug.vellum.angle` | 70 | 画面の見た目の幅（度、20〜180）。起動後に変えたときだけ反映 |
| `debug.vellum.radius` | 20 | 視聴者から画面までの距離（m、0.5〜100）。起動後に変えたときだけ反映 |
| `debug.vellum.srgb` | 1 | 0 で `GL_RGBA8`（ガンマ比較用） |
| `debug.vellum.flags` | 1 | bit0 シャープニング（起動後に変えたときだけ反映）、bit1 スーパーサンプリング |
| `debug.vellum.image` | 0 | 画像のインデックス |
| `debug.vellum.quad` | 0 | 1 で平面（丸まり具合 0）、0 で円筒（丸まり具合 1）。起動後に変えたときだけ反映 |
| `debug.vellum.recenter` | 0 | 値を変えると今向いている方向に出し直す |
| `debug.vellum.host` | 127.0.0.1 | QVDP サーバーのホスト。未設定なら USB（adb reverse）の PC につなぎに行く。`none` で静止画モード |
| `debug.vellum.port` | 9631 | QVDP サーバーのポート |
| `debug.vellum.video` | 1 | 0 で動画デコード能力なしを宣言する（client_caps。A/B 比較用） |
| `debug.vellum.decoder` | （空） | HEVC デコーダ名。空なら既定（AMediaCodec_createDecoderByType） |
| `debug.vellum.probe` | （空） | `x,y` を設定すると 1 秒に 1 回その画素の RGBA を logcat に出す（デバッグ専用） |

例:

```
adb shell setprop debug.vellum.angle 60
adb shell setprop debug.vellum.recenter 1
```

アプリは起動するとすぐ PC（既定 127.0.0.1:9631）につなぎに行き、受信した画面を表示する。
`debug.vellum.host` を `none` にしたときだけ静止画モードになり、PNG の切り替え（A/B ボタンと
`debug.vellum.image`）が効く。

```
adb shell setprop debug.vellum.host 127.0.0.1
adb shell setprop debug.vellum.host none
```

`127.0.0.1` は USB 接続（`adb reverse`）の場合。Wi-Fi で繋ぐときは PC の LAN の IP を入れる
（「PC 側サーバー」の接続例を参照）。`debug.vellum.host` が空なら、つながるまでの間は LAN 探索
（UDP 9631 のブロードキャスト。docs/protocol.md「LAN 探索」）で PC を探し、見つかればそちらへつないで
接続先を保存する。探索中も保存値（無ければ `127.0.0.1`）への接続は試し続ける。

受信中は 1 秒ごとに `net:` で始まる統計行が logcat に出る。

- `tiles` / `bytes` — 受信タイル数とバイト数（毎秒）
- `tile_cpu` — 受信スレッドでの展開・ハッシュ・RGBA 変換にかかった時間
- `apply` — レンダースレッドで GL に貼るのにかかった時間と貼ったタイル数
- `reconnect_attempts` — 接続を試みた回数（最初の 1 回を含む累計）

切断中も最後に受信した画面を出し続ける。まだ一度も config を受け取っていないときだけ何も表示しない。

## PC 側サーバー（vellum-server）

PC の画面を QVDP（`docs/protocol.md`）で Quest に送る。Windows 専用。

必要なもの:

- Visual Studio 2022（C++ によるデスクトップ開発）と CMake 3.22 以上
- Windows SDK（10.0.26100 で確認。C++/WinRT は SDK 同梱のヘッダを使う）
- キャプチャ枠を消すには Windows 11 が必要

ビルドとテスト:

```
cmake -S pc -B pc/build -G "Visual Studio 17 2022" -A x64
cmake --build pc/build --config Release
ctest --test-dir pc/build -C Release --output-on-failure
```

実行ファイルは `pc/build/Release/vellum-server.exe`。

### GUI（vellum.exe）

コマンドラインの代わりに、同じビルドで `pc/build/Release/vellum.exe` も作られる。モニタ・動画/可逆・
ビットレートを選んで開始/停止でき、Quest への接続（`adb reverse` / アプリ起動 / `debug.vellum.host`
の設定）もボタン 1 つで行う（adb は PATH → `C:\ADB\adb.exe` の順に自動検出。見つからない・複数の
Android 機器がつながっていて Quest を 1 台に絞れないときはログに理由を出す）。設定は
`%APPDATA%\vellum\settings.ini` に保存され、最小化・×で閉じるとタスクトレイに常駐する
（終了はトレイメニューから）。接続は既定で USB（bind は 127.0.0.1 固定）。

「接続」で Wi-Fi を選ぶと、この PC のプライベート範囲（10/8、172.16/12、192.168/16）の IPv4 から
待ち受けアドレスを 1 つ選んで、そのアドレスだけで待ち受ける（0.0.0.0 は使わない）。初回は Quest を
USB でつないだまま「Quest に接続」を押す（`debug.vellum.host` / `debug.vellum.port` を設定し、
Quest 側が接続先を保存する）。以後は USB なしで、Quest のアプリを起動すれば保存した接続先につなぎに行く。
PC と Quest が同じルーターの下なら、この初回の USB も要らない（Wi-Fi で待ち受けている間は LAN 探索に
答えるので、Quest のアプリを起動するだけで見つかって保存される）。ルーターが 2 段などでブロードキャストが
届かない環境では、初回だけ USB で「Quest に接続」を行う。
USB に戻すときは USB を選んで「Quest に接続」を 1 回押す（保存が 127.0.0.1 に戻る）。
Windows ファイアウォールの許可ダイアログではプライベートネットワークだけを許可する（TCP 9631 と
LAN 探索の UDP 9631）。QVDP も LAN 探索も平文・認証なしなので、Wi-Fi は信頼できる LAN でだけ使う
（開始時にログへ警告を出す）。

| オプション | 既定 | 内容 |
| --- | --- | --- |
| `--capture [index]` | - | モニタをキャプチャして送る。index は `--list-monitors` の番号（省略時 0 = 主モニタ） |
| `--list-monitors` | - | モニタの一覧（index、デバイス名、解像度、主モニタか）を出して終了する |
| `--no-cursor` | - | マウスカーソルをキャプチャに描き込まない |
| `--synthetic` | ○ | 合成パターンを送る（`--scenario idle / typing / window / full / burst`） |
| `--dir <path>` | - | `<path>` の PNG をファイル名順に送る（`--width` / `--height` と同じサイズであること） |
| `--bind <addr>` | 127.0.0.1 | 待ち受ける IPv4 アドレス |
| `--port <n>` | 9631 | 待ち受けるポート |
| `--fps <n>` | 10（`--capture` 時は 120） | 合成パターン・PNG では画面を調べて送る回数（毎秒）。`--capture` では送る頻度の上限（画面が変わったときだけ送る） |
| `--video <mode>` | hevc | `hevc` は全画面を HEVC 動画で送る。AMD GPU（AMF 対応）が必要で、エンコーダの初期化に失敗した場合は可逆差分（tile_batch）のみで動く。`off` は可逆差分のみ |
| `--video-bitrate <n>` | 50 | 動画のビットレート（Mbps） |

`--capture` の画面サイズはモニタの解像度で決まる（`--width` / `--height` は無視）。Quest が受け付ける
1 辺 8192px 以下・合計 16M ピクセル以下を超える画面は送らない。解像度を変えると config を送り直し、
モニタが外れたときは、起動時に選んだモニタと同じデバイス名（`\\.\DISPLAY2` など。`--list-monitors` に出る名前）
のモニタがつながるまで 2 秒ごとに探して開き直す。別のモニタには切り替えない。その間は画面を更新しない。

**キャプチャ中の黄色い枠は常に消している。** 画面上にはキャプチャ中であることを示すものが出ないので、
起動ログの `capture border disabled (no on-screen capture indicator)` とサーバーのウィンドウで判断すること。

### 接続例

USB（既定）。サーバーはループバックだけで待ち受け、`adb reverse` で Quest の 9631 番を PC に繋ぐ。

```
pc\build\Release\vellum-server.exe --capture
adb reverse tcp:9631 tcp:9631
adb shell setprop debug.vellum.host 127.0.0.1
```

使い終わったら `adb reverse --remove-all` で転送を外す。残しておくと、次にサーバーを起動したとき
Quest のアプリがそのまま繋がり、画面が流れ始める。

Wi-Fi。LAN に向けて待ち受け、Quest には PC の LAN の IP を設定する。ループバック以外で待ち受けると
LAN 探索にも答えるので（`discovery: answering on <addr>:9631`）、同じルーターの下なら `setprop` は省ける。

```
pc\build\Release\vellum-server.exe --capture --bind 0.0.0.0
adb shell setprop debug.vellum.host 192.168.1.10
```

QVDP は平文で認証もない。ループバック以外で待ち受けると同じネットワークの誰でも画面を受信できるので、
起動時に `WARNING` を出す。信頼できる LAN でだけ使い、外からは Tailscale などでリンクごと保護すること。

サーバーは 1 秒ごとに `[stat]` 行を出す。

- `fps` / `tiles` — 画面を調べた回数と、1 回あたりの変化タイル数
- `sent` / `ratio` — 送信量と LZ4 の圧縮率
- `cap` — Windows.Graphics.Capture から届いたフレーム数（毎秒。画面が変わったときだけ届く）
- `readback` — GPU から画面を読み戻すのにかかった時間（平均と最大）
- `(idle)` — 3 秒以上 tile_batch を送っていない（tile_hashes は 5 秒ごとに送り続ける）

## ホストでの単体テスト

受信パケットの解析（`quest/app/src/main/cpp/net_protocol.cpp`）はソケットにも Android にも依存しないので、
PC 上でテストできる。APK のビルドとは独立した CMake プロジェクトになっている。

```
cmake -S quest/app/src/main/cpp/tests -B build/quest-tests
cmake --build build/quest-tests
ctest --test-dir build/quest-tests -C Debug --output-on-failure
```
