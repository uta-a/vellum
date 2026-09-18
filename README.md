# vellum

Quest 3S を PC の作業用ディスプレイとして使うネイティブ OpenXR アプリ。文字の可読性を最優先にし、
PC 側で生成した専用の仮想ディスプレイを、コンポジションレイヤーに等倍で表示する。

現在はフェーズ1（静止画をシリンダーレイヤーに表示して可読性を検証）まで完了。
測定結果は `docs/phase1-results.md`、フェーズごとのタスクは `docs/tasks.md`。

## 構成

- `quest/` — Quest 側アプリ（C++ / OpenXR / GLES、NativeActivity）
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

コントローラーの A / B で画像を切り替える。その他は `adb shell setprop` で変更し、500ms 以内に反映される。

| プロパティ | 既定 | 内容 |
| --- | --- | --- |
| `debug.vellum.angle` | 70 | シリンダーの `centralAngle`（度） |
| `debug.vellum.radius` | 20 | シリンダーの半径（m）。見かけの距離が変わる |
| `debug.vellum.srgb` | 1 | 0 で `GL_RGBA8`（ガンマ比較用） |
| `debug.vellum.flags` | 1 | bit0 シャープニング、bit1 スーパーサンプリング |
| `debug.vellum.image` | 0 | 画像のインデックス |
| `debug.vellum.quad` | 0 | 1 で quad レイヤー |
| `debug.vellum.recenter` | 0 | 値を変えると今向いている方向に出し直す |
| `debug.vellum.host` | （空） | QVDP サーバーのホスト。設定すると受信モードになる |
| `debug.vellum.port` | 9631 | QVDP サーバーのポート |

例:

```
adb shell setprop debug.vellum.angle 60
adb shell setprop debug.vellum.recenter 1
```

`debug.vellum.host` を設定している間は PC から受信した画面を表示し、PNG の切り替え（A/B ボタンと
`debug.vellum.image`）は効かない。空にすると切断して静止画モードに戻る。

```
adb shell setprop debug.vellum.host 192.168.1.10
adb shell setprop debug.vellum.host ""
```

受信中は 1 秒ごとに `net:` で始まる統計行が logcat に出る。

- `tiles` / `bytes` — 受信タイル数とバイト数（毎秒）
- `tile_cpu` — 受信スレッドでの展開・ハッシュ・RGBA 変換にかかった時間
- `apply` — レンダースレッドで GL に貼るのにかかった時間と貼ったタイル数
- `reconnect_attempts` — 接続を試みた回数（最初の 1 回を含む累計）

切断中も最後に受信した画面を出し続ける。まだ一度も config を受け取っていないときだけ何も表示しない。

## ホストでの単体テスト

受信パケットの解析（`quest/app/src/main/cpp/net_protocol.cpp`）はソケットにも Android にも依存しないので、
PC 上でテストできる。APK のビルドとは独立した CMake プロジェクトになっている。

```
cmake -S quest/app/src/main/cpp/tests -B build/quest-tests
cmake --build build/quest-tests
ctest --test-dir build/quest-tests -C Debug --output-on-failure
```
