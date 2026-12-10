# Vellum 2.0

Meta Quest 3S 向けの低遅延ネイティブ OpenXR 仮想ディスプレイアプリ（**Windows / macOS 両対応**）。
ハードウェア HEVC エンコード・静止リファイン・最大 3 画面マルチモニタ・低遅延オーディオ転送により、文字の可読性と滑らかさを両立します。

## 主な機能

- **クロスプラットフォーム PC ホスト（Windows / macOS）**
  - **Windows**: `Windows.Graphics.Capture` + AMD AMF HEVC（GPU 直結・`PEAK_CONSTRAINED_VBR` + サイクリック Intra Refresh）+ WASAPI ループバック音声
  - **macOS**: `ScreenCaptureKit`（映像・音声）+ Apple `VideoToolbox` HEVC + POSIX ソケット
  - **共通 Desktop UI**: Tauri v2 + React / TypeScript による Win / Mac 共通アプリ（複数モニタ選択、USB / Wi-Fi 切替、ビットレート・音声制御、トレイ常駐）
- **Quest 3S ネイティブ空間 UI**
  - **最大 3 画面マルチモニタ**: 120Hz OpenXR コンポジションレイヤー同時デコード、画面ごとの配置保存、Arc 自動整列（メイン正面 80°・サブ左側 40°）
  - **直感的な空間操作**: 片手つかみ＆スティック押し引き、Immersed 風の **両手ピンチズーム＆移動**（トリガー／グリップ両対応）
  - **自動非表示 Floating Dock & Host Picker**: 3 秒無操作で自動非表示、Win / Mac LAN 自動検出 + USB Direct 切替
  - **低遅延オーディオ**: QVDP `type=11`（48kHz ステレオ PCM）→ Quest AAudio 低遅延再生

## ディレクトリ構成

```text
vellum/
├── desktop/                     # Win/Mac 共通デスクトップ UI（Tauri v2 + React / TypeScript）
│   ├── src/                     # フロントエンド UI
│   └── src-tauri/               # Rust バックエンド（IPC クライアント・ADB・設定・トレイ）
├── pc/                          # ネイティブ C++17 ストリーミングエンジン（vellum-server）
│   ├── src/
│   │   ├── main.cpp             # CLI / IPC (--ipc) エントリポイント
│   │   ├── core/                # プロトコル・タイル・Annex-B・動画セッション・静止リファイン
│   │   ├── ipc/                 # NDJSON stdin/stdout RPC
│   │   ├── server/              # サーバー本体・画面チャネル・ランナー
│   │   └── platform/            # OS 固有層（win/ および mac/）
│   ├── tests/                   # C++ 単体テスト（11 スイート）
│   └── third_party/             # AMF ヘッダ・LZ4・stb_image
├── quest/                       # Meta Quest 3S ネイティブ OpenXR クライアント（Android NDK）
│   └── app/src/main/cpp/
│       ├── main.cpp             # OpenXR メインループ・入力状態機械
│       ├── xr/                  # OpenXR セッション・コントローラー入力・設定
│       ├── net/                 # TCP 受信・QVDP 解析・LAN 探索・接続先保存
│       ├── video/               # MediaCodec HEVC デコーダ・レイヤー描画・遅延計測
│       ├── ui/                  # 空間 UI（Dock / Host Picker / 両手操作 / 配置保存）
│       ├── audio/               # AAudio 低遅延再生・ロックフリーリングバッファ
│       └── tests/               # ホスト C++ 単体テスト（8 スイート）
├── docs/                        # 設計書・プロトコル仕様・利用手順
└── .github/workflows/ci.yml     # Windows / macOS 自動ビルド & テスト CI
```

## ビルド手順

詳しい起動・接続手順は [docs/usage.md](docs/usage.md)、仕様は [docs/protocol.md](docs/protocol.md) / [docs/redesign-spec.md](docs/redesign-spec.md) / [docs/cross-platform-design.md](docs/cross-platform-design.md) を参照してください。

### 1. PC エンジン（`vellum-server`）

**Windows（Visual Studio 2022 / x64）**:

```powershell
cmake -S pc -B pc/build -G "Visual Studio 17 2022" -A x64
cmake --build pc/build --config Release --parallel
ctest --test-dir pc/build -C Release --output-on-failure
```

**macOS（Apple Silicon / macOS 13+）**:

```bash
cmake -S pc -B pc/build -DCMAKE_BUILD_TYPE=Release
cmake --build pc/build --parallel
ctest --test-dir pc/build --output-on-failure
```

### 2. デスクトップ UI（Tauri v2）

```powershell
cd desktop
npm ci
npm run build
cd src-tauri
cargo build --release --features custom-protocol
```

生成された `desktop/src-tauri/target/release/vellum-desktop.exe`（macOS は `vellum-desktop`）を起動すると、同じリポジトリ内の `vellum-server` を自動で検出して IPC 接続します。

### 3. Quest 3S アプリ

`quest/local.properties` に Android SDK パスを記載（`sdk.dir=...`、JDK 21 / NDK 27 / CMake 3.22.1 が必要）:

```powershell
$env:JAVA_HOME = 'C:\Program Files\Microsoft\jdk-21.0.11.10-hotspot'
cd quest
.\gradlew.bat assembleDebug
adb install -r app\build\outputs\apk\debug\app-debug.apk
```

Quest ホスト単体テスト:

```powershell
cmake -S quest/app/src/main/cpp/tests -B build/quest-tests
cmake --build build/quest-tests --config Release --parallel
ctest --test-dir build/quest-tests -C Release --output-on-failure
```
