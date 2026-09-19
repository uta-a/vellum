# 使い方（起動手順とコマンド集）

PC の画面を Quest 3S に映すまでの手順。コマンドはすべて PowerShell で、リポジトリのルート
（`C:\Users\utaaa\Documents\vscode\vellum`）から実行する。

## 0. 前提

- Quest 3S を USB で PC につなぎ、ヘッドセット内で USB デバッグを許可している
- `adb devices` に Quest（`Quest 3S`）が 1 台だけ出ている。別の Android 機器がつながっていたら外す

```powershell
adb devices
adb shell getprop ro.product.model   # "Quest 3S" と出ること
```

## 0b. GUI で使う場合

コマンドを毎回打ちたくなければ `pc\build\gui\Release\vellum.exe` を使う。モニタ・動画/可逆・ビットレートを
選んで「開始」、Quest への接続は「Quest に接続」ボタン（内部で `adb reverse` / `am start` /
`setprop debug.vellum.host` を実行する。複数の Android 機器がつながっているときはモデル名に
"Quest" を含む機器を自動で選ぶ）。設定は `%APPDATA%\vellum\settings.ini` に保存され、最小化・×で
閉じるとタスクトレイに常駐する。Wi-Fi で使う場合は「6. Wi-Fi で使う場合」を参照。
以降の手順は CLI（`vellum-server.exe`）を直接使う場合のもの。

## 1. ビルド（コードを変えたときだけ）

PC 側サーバー:

```powershell
cmake -S pc -B pc\build -G "Visual Studio 17 2022" -A x64   # 初回だけ
cmake --build pc\build --config Release
```

Quest 側アプリ（ビルドして Quest に入れる）:

```powershell
$env:JAVA_HOME = 'C:\Program Files\Microsoft\jdk-21.0.11.10-hotspot'
cd quest
.\gradlew.bat assembleDebug
adb install -r app\build\outputs\apk\debug\app-debug.apk
cd ..
```

## 2. 起動（USB 接続）

ターミナルを 2 つ使う。

**ターミナル A: サーバーを起動する**（主モニタを送る。Ctrl+C で止まる）

```powershell
pc\build\Release\vellum-server.exe --capture 0
```

モニタを選ぶときは先に一覧を見る。

```powershell
pc\build\Release\vellum-server.exe --list-monitors
pc\build\Release\vellum-server.exe --capture 1
```

**ターミナル B: Quest をつなぐ**

```powershell
adb reverse tcp:9631 tcp:9631
adb shell am start -n dev.uta.vellum/android.app.NativeActivity
```

Quest のアプリは起動するとすぐ 127.0.0.1:9631（`adb reverse` 経由で PC）につなぎに行く。

ヘッドセットをかぶると PC の画面が見える。正面に出ていなければ出し直す（値は毎回変える）。

```powershell
adb shell setprop debug.vellum.recenter 1
```

## 2b. 動画モードと可逆モード

既定では全画面を HEVC 動画で送る（`--video hevc`）。ゲームの戦闘画面のように画面全体が動き続けても
USB の帯域に収まり、文字の読みやすさも可逆と変わらない。

可逆差分（タイルごとの無劣化転送）で送りたいときは `--video off` を付ける。

```powershell
pc\build\Release\vellum-server.exe --capture 0 --video off
```

- 接続した最初から動画で送る（Quest が動画に対応していなければ、1 秒待ってから可逆で送る）
- AMD の GPU（AMF 対応）が必要。エンコーダの初期化に失敗したときは理由を 1 行出して、可逆差分だけで動く
- ビットレートは `--video-bitrate 80` のように Mbps で変えられる（既定 50）
- 画面が止まっている間は、可逆と同じく何も送らない

Quest 側で動画を受けないようにする（比較用）。つなぐ前に設定する。

```powershell
adb shell setprop debug.vellum.video 0    # 1 で戻す（既定 1）
```

## 2c. Quest 専用の仮想ディスプレイ

実モニタとは別に Quest 用の仮想モニタを 1 枚足し、そこにウィンドウを置いて作業する。
ドライバは [Virtual Display Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver)（MIT、署名済み、
ユーザーモードドライバ）を使う。

**入れる（初回だけ。管理者権限が必要）**

1. Releases から最新版（25.7.23 以降）の Virtual Driver Control を落として実行し、ドライバをインストールする。
   この Windows のビルド（26200）では古い版で複数画面時にブルースクリーンの報告があるので、必ず最新版を使う
2. Virtual Driver Control で、仮想モニタを 1 枚、次の解像度・120Hz で使えるようにする
   （比べて決めるので 3 つとも入れておく）: 1280×800、1920×1200、2560×1600
3. Windows の「設定 > システム > ディスプレイ」で仮想モニタを選び、解像度と拡大率を決める
   - 1280×800 と 1920×1200 は拡大率 100%、2560×1600 は 200%
   - 「表示画面を拡張する」にし、メインのディスプレイは実モニタのままにする

**送る**

```powershell
pc\build\Release\vellum-server.exe --list-monitors   # 仮想モニタの index を確かめる
pc\build\Release\vellum-server.exe --capture 1       # その index を指定する
```

GUI ではモニタの一覧から仮想モニタを選ぶ。解像度を変えるとサーバーが自動で送り直す。

複数のモニタを 1 本の接続で送るときは index をカンマで区切る（最大 3 つ、重複不可。書いた順に
screen 0, 1, 2 になり、先頭が screen 0）。

```powershell
pc\build\Release\vellum-server.exe --capture 1,2
```

- Quest 側が複数画面に対応していなければ（今の Quest ビルド）、先頭のモニタ（screen 0）だけが届く
- 画面ごとにエンコーダを持つ。エンコーダを作れなかった画面だけが可逆差分で送る
- ログの統計は screen 0 が `[stat]`/`[lat]` のまま、それ以外は `[stat s1]`/`[lat s1]` のように画面の印が付く
- 複数画面の交渉が成立すると、モニタの識別子（モニタ名を含む）がクライアントに送られる

**解像度の決め方**

同じ文章（エディタなど）を 3 つの解像度で表示し、Quest で無理なく読めて作業領域が一番広いものを選ぶ。
結果は `docs/phase3-results.md` に記録する。

**外す**

Virtual Driver Control からアンインストールする（またはデバイスマネージャーで仮想ディスプレイを無効にする）。

### 文字の描画（ClearType）

動画モードは色の情報を間引いて送るので、ClearType（色付きのサブピクセル描画）は文字のふちに色にじみが出やすい。
Quest で読むときは ClearType を切り、灰色のなめらかな描画にする。

1. スタートメニューで「ClearType テキストの調整」を開く（`cttune`）
2. 「ClearType を有効にする」のチェックを外し、最後まで進めて完了する

システム全体の設定なので、実モニタの文字の見え方も変わる。戻すときは同じ画面でチェックを入れ直す。

## 3. 終了（必ずやる）

1. ターミナル A で Ctrl+C してサーバーを止める
2. 転送を消す

```powershell
adb reverse --remove tcp:9631
```

Quest のアプリは接続先が未設定でも 127.0.0.1:9631 につなぎに行く。`adb reverse` を残したままにすると、
次にサーバーを起動した瞬間に Quest のアプリがつながり、画面が流れ始める。キャプチャ中の黄色い枠は常に消しているので、画面上では気づけない。

## 4. よく使う調整

| やりたいこと | コマンド |
| --- | --- |
| 表示を広げる / 狭める | `adb shell setprop debug.vellum.angle 80`（既定 70） |
| 見かけの距離を変える | `adb shell setprop debug.vellum.radius 20`（m、既定 20） |
| 正面に出し直す | `adb shell setprop debug.vellum.recenter 2`（値を変えるたびに実行される） |
| リフレッシュレートを固定する | `adb shell setprop debug.vellum.refresh 90`（0 で最大） |
| シャープニングを切る | `adb shell setprop debug.vellum.flags 0`（既定 1） |
| マウスカーソルを送らない | サーバーを `--no-cursor` 付きで起動 |
| 送る頻度の上限を変える | サーバーを `--fps 240` などで起動（キャプチャ時の既定は 120） |
| 可逆差分で送る | サーバーを `--video off` 付きで起動（「2b. 動画モードと可逆モード」を参照） |

## 5. 状態の確認

Quest 側のログ（1 秒ごとの `net:` 行に受信量・遅延・リフレッシュレートが出る）:

```powershell
adb logcat -s vellum
```

PC 側は、サーバーのターミナルに 1 秒ごとに `[stat]` 行（送信量・圧縮率・往復時間 `rtt`）と
`[lat]` 行（遅延の内訳。`total` がフレーム到着から送信完了まで）が出る。

動画モードで見る項目:

| 場所 | 項目 | 内容 |
| --- | --- | --- |
| PC `[stat]` | `mode=` | `lossless`（可逆差分）か `video`（動画） |
| PC `[stat]` | `idr=` | その 1 秒に送ったキーフレームの数 |
| PC `[lat]` | `enc` | 1 フレームのエンコード時間 |
| Quest `net:` | `vfps` | 表示した動画のフレーム数（毎秒） |
| Quest `net:` | `dec` | 受信からデコード完了まで |
| Quest `net:` | `vlatency_display` | 受信から表示まで（平均/最大） |

## 6. Wi-Fi で使う場合

Quest から PC に TCP で届くこと。今の環境は Quest が 192.168.10.x（親ルーターの下のもう 1 台のルーター）、
PC が 192.168.1.x だが、Quest → PC の向きは通ることを確認している（ping は Windows が応答しないので通らない）。

```powershell
pc\build\Release\vellum-server.exe --capture 0 --bind 192.168.1.4
adb shell setprop debug.vellum.host 192.168.1.4    # PC の LAN の IP
```

ループバック以外で待ち受けると、同じアドレスの UDP 9631 で LAN 探索（docs/protocol.md「LAN 探索」）にも
答える（ログに `discovery: answering on 192.168.1.4:9631` が出る）。PC と Quest が同じルーターの下なら、
`setprop` をしなくても Quest が PC を見つけてつなぎ、その接続先を保存する。

QVDP は平文で認証もない。`--bind 0.0.0.0` にすると同じネットワークの誰でも画面を受信できる。
初回は Windows ファイアウォールの許可ダイアログが出るので、プライベートネットワークだけ許可する。
ファイアウォールは TCP 9631 に加えて UDP 9631 の受信も許可が要る（許可ダイアログはプログラム単位なので
通常はそのまま両方通る。規則を手で作る場合は UDP も足す）。

GUI（`vellum.exe`）の場合:

1. 「接続」で Wi-Fi を選び、待ち受けアドレス（この PC のプライベート範囲の IPv4 とアダプタ名）を選んで「開始」。
   選んだアドレスだけで待ち受け、ログに「LAN に公開中（平文・認証なし）」の警告が出る
2. PC と Quest が同じルーターの下なら、USB なしで Quest のアプリを起動するだけでよい。Quest が LAN 探索で
   PC を見つけてつなぎ、接続先をアプリの内部ストレージ（`connection.txt`）に保存する。探索中は Quest の
   状態表示に `SEARCHING LAN / 127.0.0.1:9631` のように出る
3. ルーターが 2 段になっているなどでブロードキャストが PC に届かない環境では見つからない。その場合は
   初回だけ Quest を USB でつなぎ、「Quest に接続」を押す（`adb reverse` はせず、アプリの起動と
   `debug.vellum.port` / `debug.vellum.host` の設定を行う）。Quest はこの接続先を保存する
4. 以後は USB 不要。Quest でアプリを起動すれば、保存した接続先につなぎに行く（PC の IP が変わっても、
   探索で見つかれば新しいアドレスに切り替えて保存し直す）

「切断」は `debug.vellum.host` を空に戻すだけで、保存した接続先は Quest に残る。USB に戻すときは
USB を選んで「Quest に接続」を 1 回押す（`127.0.0.1` が保存される）。Windows ファイアウォールの
許可ダイアログではプライベートネットワークだけを許可する。平文・認証なしなので、信頼できる LAN でだけ使う。

## 7. うまくいかないとき

| 症状 | 確認すること |
| --- | --- |
| Quest に何も映らない | `adb reverse --list` に `tcp:9631` があるか。`adb shell getprop debug.vellum.host` が空か `127.0.0.1` か |
| Wi-Fi で見つからない（`SEARCHING LAN` のまま） | サーバーのログに `discovery: answering on ...` が出ているか。ファイアウォールで UDP 9631 の受信が許可されているか。PC と Quest が同じルーターの下か（2 段のときは 6 の手順 3） |
| 真っ黒のまま | サーバーのログに `capture:` のエラーが出ていないか。`--list-monitors` の番号が合っているか |
| `adb install` が失敗する | `adb devices` に別の機器（タブレットなど）が出ていないか |
| ヘッドセットを外すと止まる | 正常。装着を外すとアプリが一時停止し、かぶり直すと再開する |
| 表示が正面にない | `debug.vellum.recenter` の値を変える |
