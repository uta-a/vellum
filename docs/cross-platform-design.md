# vellum Win / Mac 両対応 改良設計書

作成日: 2026-12-08  
対象: 現行 `vellum`（Windows 専用 `pc/` + Quest 3S ネイティブ OpenXR クライアント `quest/`）を、既存資産と QVDP v1 プロトコルを活かしたまま **Windows / macOS 両対応** へ改良するための設計。

---

## 1. 設計方針とゴール

### 1.1 基本方針（「改良」としてのアプローチ）
- **Quest 3S 側（`quest/`）と QVDP v1 プロトコルは原則そのまま維持する**
  - 現行の `quest/` は TCP 上の QVDP v1（HEVC Annex-B / LZ4 64×64 タイル差分 / `screen_list` / QVDD LAN 探索）のみに依存しており、ホスト OS に依存しない。
  - macOS サーバーが同じ QVDP v1 仕様（BT.709 limited range HEVC Annex-B + BGRA8 タイル）を出力することで、Quest 側アプリは **Windows とも macOS とも同一バイナリで接続可能** にする。
- **既存の OS 非依存コアを最大限に再利用する**
  - 現行 `pc/` は既に `vellum_core`（プロトコル・タイル・LZ4・Annex-B・LAN 探索ロジック・複数画面管理）と `gui_core`（INI 設定・adb 解析・LAN IP フィルタ）が綺麗に分離されている。
  - これらを共通層として活かし、OS 依存部だけを薄いプラットフォーム抽象化層（`platform/win/`・`platform/mac/`）へ切り出す。
- **ゼロコピー・低遅延の設計思想を macOS でも崩さない**
  - Windows で実現した「WGC → D3D11 Texture → AMD AMF（CPU 読み戻しなし）」と同じ思想を、macOS では **「ScreenCaptureKit → IOSurface バックド `CVPixelBuffer` → VideoToolbox HEVC（ユニファイドメモリ上でゼロコピー）」** で再現する。
- **既存の Windows 機能・テストを壊さない（段階的移行）**
  - ディレクトリ構造は既存の `pc/` をベースに最小限の移動にとどめ、Windows の `vellum-server.exe` / `vellum.exe` / `ctest` の回帰を防ぎながら段階的に macOS 対応を積み上げる。

### 1.2 対象環境
| プラットフォーム | 対象 OS / ハードウェア | キャプチャ | ハードウェア HEVC | GUI |
| --- | --- | --- | --- | --- |
| **Windows** | Windows 11 x64（現行維持） | Windows.Graphics.Capture (WGC) | AMD AMF（＋将来 NVENC / QSV / MFT 拡張可） | Win32 ネイティブ（`vellum.exe`） |
| **macOS** | macOS 13 Ventura 以降（推奨 14 Sonoma+）<br>Apple Silicon 優先（Universal Binary 対応可） | ScreenCaptureKit (`SCStream`) | VideoToolbox (`VTCompressionSession`) | AppKit メニューバー常駐アプリ（`Vellum.app`） |
| **Quest** | Meta Quest 3S（OpenXR / Android NDK） | — | MediaCodec (`AMediaCodec`) | OpenXR レイヤー UI（現行継続） |

---

## 2. 全体アーキテクチャ

現行の Windows 依存箇所をプラットフォーム層へ押し下げ、共通コア（C++17）の上に Windows / macOS それぞれのネイティブ実装を載せる。

```
┌────────────────────────────────────────────────────────────────────┐
│                       共通コア（C++17 / 100% OS 非依存）              │
│  vellum_core : protocol / tiles / encoder(LZ4) / annexb(+HVCC変換)  │
│                video_session / discovery / multi_screen / address  │
│  gui_core    : settings INI / adb 出力解析 / Quest 選択 / LAN IP    │
│  server_core : ServerRunner / SessionScreen / FrameSource(合成/PNG) │
└───────────────────────────────┬────────────────────────────────────┘
                                │ プラットフォーム抽象化境界
        ┌───────────────────────┴───────────────────────┐
        ▼                                               ▼
┌───────────────────────────┐           ┌───────────────────────────┐
│   platform/win/ (Win32)   │           │   platform/mac/ (Obj-C++) │
├───────────────────────────┤           ├───────────────────────────┤
│ Socket   : Winsock2       │           │ Socket   : POSIX + BSD    │
│ Capture  : WGC + D3D11    │           │ Capture  : ScreenCaptureKit│
│ Encoder  : AMD AMF        │           │ Encoder  : VideoToolbox   │
│            (拡張口あり)     │           │ VDisplay : CGVirtualDisplay│
│ Sys/Net  : IPHelper, Win32│           │            (任意/外部併用) │
│ GUI      : Win32 + Tray   │           │ Sys/Net  : getifaddrs,    │
│            (vellum.exe)   │           │            posix_spawn    │
│                           │           │ GUI      : AppKit MenuBar │
│                           │           │            (Vellum.app)   │
└───────────────────────────┘           └───────────────────────────┘
```

---

## 3. モジュール別の改良設計

### 3.1 ネットワーク・OS プリミティブ層（`platform/socket_*`, `platform/os_*`）

現行の `server.cpp` と `discovery_responder.cpp` は Winsock2 に直接依存している。これを小さな内部ラッパー（`net_socket.h`）に吸収する。

| 項目 | Windows (`Winsock2`) | macOS (`POSIX / BSD`) |
| --- | --- | --- |
| ソケット型 | `SOCKET` (`uintptr_t`) / `INVALID_SOCKET` | `int` / `-1`（共通型 `SocketHandle` でラップ） |
| 初期化 | `WSAStartup` / `WSACleanup` | 不要（no-op） |
| クローズ / シャットダウン | `closesocket()` / `shutdown(SD_BOTH)` | `close()` / `shutdown(SHUT_RDWR)` |
| タイムアウト設定 | `SO_RCVTIMEO` / `SO_SNDTIMEO` (`DWORD` ms) | `SO_RCVTIMEO` / `SO_SNDTIMEO` (`struct timeval`) |
| ポート排他 / 再利用 | `SO_EXCLUSIVEADDRUSE` | `SO_REUSEADDR`（TCP） / `SO_REUSEADDR` + `SO_REUSEPORT`（UDP 探索は単一 bind） |
| 切断時シグナル抑止 | なし | `SO_NOSIGPIPE` をソケットに設定（`SIGPIPE` でプロセスが落ちるのを防止） |
| UDP ICMP エラー抑止 | `WSAIoctl(SIO_UDP_CONNRESET, FALSE)` | 不要（BSD ソケットは未接続 UDP で `ECONNRESET` を返さない） |
| エラー取得 | `WSAGetLastError()` | `errno` |
| ホスト名取得 (`LocalComputerName`) | `GetComputerNameExW` | `SCDynamicStoreCopyComputerName`（失敗時 `gethostname()`） |
| タイマー精度 | `timeBeginPeriod(1)` / `timeEndPeriod(1)` | 不要（送信スレッドに `pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0)` を設定） |
| CLI シグナル処理 (`main.cpp`) | `SetConsoleCtrlHandler` | `sigaction(SIGINT / SIGTERM)` + `atomic<bool>` |

> **設計ポイント**: `Server` クラスと `DiscoveryResponder` クラスのロジック（`ScreenChannel`、流量制御 `BatchAckTracker`、ping/pong、レート制限）は OS 間で完全に同一のまま維持し、ソケット操作だけ `net_socket` ヘルパー経由にする。

---

### 3.2 GPU サーフェス受け渡しの抽象化（`FrameSource` ⇔ `VideoEncoder`）

現行では `frame_source.h` と `video_encoder.h` に `ID3D11Device*` と `ID3D11Texture2D*` が直接現れている。これを OS 非依存のハンドル表現へ置き換える。

```cpp
// pc/src/gpu_surface.h（新規）
namespace qvdp {

enum class GpuBackend {
    kNone,           // CPU バッファのみ（合成パターン・PNG・読み戻しフォールバック）
    kD3D11,          // Windows: device=ID3D11Device*, texture=ID3D11Texture2D*
    kCVPixelBuffer,  // macOS:   device=nullptr,       texture=CVPixelBufferRef (IOSurface-backed BGRA8)
};

struct GpuDeviceHandle {
    GpuBackend backend = GpuBackend::kNone;
    void* native = nullptr;
};

struct GpuFrameHandle {
    GpuBackend backend = GpuBackend::kNone;
    void* native = nullptr;
};

}  // namespace qvdp
```

- `FrameSource` のインターフェース変更:
  - `virtual GpuDeviceHandle GpuDevice() const { return {}; }`
  - `virtual GpuFrameHandle GpuFrame() const { return {}; }`
  - `GpuDeviceGeneration()` はそのまま維持（Windows の D3D11 デバイスロスト復帰だけでなく、macOS でディスプレイ構成変更やストリーム再生成が起きたときのエンコーダ再構築トリガーにも流用できる）。
- `SessionScreen` は `GpuBackend` の中身を意識せず、`source_->GpuDevice()` を `VideoEncoder::Init()` へ、`source_->GpuFrame()` を `VideoEncoder::EncodeGpuFrame()` へそのまま渡すだけになる。

---

### 3.3 画面キャプチャ層（macOS: ScreenCaptureKit）

`pc/src/capture_source.cpp` を以下に分割する。
- `pc/src/platform/win/capture_source_win.cpp`（現行 WGC 実装をそのまま移動）
- `pc/src/platform/mac/capture_source_mac.mm`（Objective-C++、ScreenCaptureKit 実装）

#### macOS キャプチャの具体的な設計
1. **モニタ列挙 (`ListMonitors`)**
   - `SCShareableContent`（または `CGGetActiveDisplayList`）で接続中のディスプレイを取得。
   - index 0 は必ず主ディスプレイ（`CGMainDisplayID()`）。
   - **安定した識別子 (`MonitorInfo::key`)**:
     - `CGDisplayCreateUUIDFromDisplayID(displayID)` → `CFUUIDCreateString` を `MakeMonitorKey` に通す（再起動や再接続でも安定、かつ QVDP の `key_len <= 64` 制限内に収まる）。
   - **解像度の扱い（Retina / HiDPI 注意点）**:
     - `SCDisplay.width` / `height` は論理ポイント単位であるため、`CGDisplayCopyDisplayMode` の `CGDisplayModeGetPixelWidth` / `GetPixelHeight`（実際のバッキングピクセル数）を確認し、`SCStreamConfiguration.width` / `height` に実ピクセル解像度を指定する。
     - 例: 論理 1440×900 (2x) の場合、実ピクセルは 2880×1800（5.18M px ≤ 16M px 上限）となり、文字の滲みのない高精細表示が可能。
     - 16M ピクセル（例: 6K Pro Display XDR の 6016×3384 = 20.3M px）を超える場合は、現行 Windows と同じく `CaptureLimits` 超過として `kUnavailable` にするか、将来オプションで整数縮小（1/2）を選べる余地を残す。
2. **フレーム取得 (`SCStream` + `SCStreamOutput`)**
   - `SCStreamConfiguration`:
     - `pixelFormat = kCVPixelFormatType_32BGRA`（QVDP の BGRA8 と一致）
     - `showsCursor = captureCursor`
     - `minimumFrameInterval = CMTimeMake(1, maxFps)`（既定 120fps）
     - `queueDepth = 3`（最新フレーム優先、遅延蓄積防止）
     - `colorSpaceName = kCGColorSpaceSRGB`（Quest 側の `GL_SRGB8_ALPHA8` と整合）
   - **動画モード (`SetVideoMode(true)`)**:
     - `CMSampleBufferGetImageBuffer(sampleBuffer)` から `CVPixelBufferRef` を `CVPixelBufferRetain` して最新フレームとして保持（古い未処理フレームは即 `Release` してドロップ）。
     - `Frame()` 呼び出し時に CPU コピーを行わず、`GpuFrame()` でその `CVPixelBufferRef` を返す。
   - **可逆モード (`SetVideoMode(false)`)**:
     - `CVPixelBufferLockBaseAddress(..., kCVPixelBufferLock_ReadOnly)` で `CVPixelBufferGetBaseAddress` / `GetBytesPerRow` を読み、`std::vector<uint8_t>` へコピー（既存 `TileGrid` と同じ BGRA8 配列）。
     - `SCStreamFrameInfoDirtyRects` 添付メタデータが取れる場合は `DirtyRects()` に変換して返し、差分スキャンを高速化する。
3. **権限とモニタ切断復帰**
   - 開始前に `CGPreflightScreenCaptureAccess()` を確認。未許可なら明確なエラーメッセージを返し、GUI から「システム設定 → プライバシーとセキュリティ → 画面収録」を開けるようにする。
   - ディスプレイ切断時は `SCStreamDelegate` のエラー通知または `CGDisplayRegisterReconfigurationCallback` を検知し、Windows 版と同様に同じ UUID (`key`) のディスプレイが復帰するまで 2 秒ごとにポーリングして再接続する。

---

### 3.4 ハードウェア HEVC エンコーダ層（Win: AMF+拡張口 / Mac: VideoToolbox）

`VideoEncoder` の内部をバックエンド差し替え可能な構成にする。

```cpp
// pc/src/video_encoder.h（改良後）
class VideoEncoder {
public:
    bool Init(int width, int height, int fps, int bitrateMbps, std::string* error,
              GpuDeviceHandle sharedDevice = {});

    // CPU BGRA8 入力（--synthetic / --dir / GPU 非共有時）
    bool Encode(const uint8_t* bgra, size_t stride, bool forceIdr,
                std::vector<uint8_t>* out, bool* isIdr, std::string* error);

    // GPU サーフェス直接入力（Win: ID3D11Texture2D* / Mac: CVPixelBufferRef）
    bool EncodeGpuFrame(GpuFrameHandle frame, bool forceIdr,
                        std::vector<uint8_t>* out, bool* isIdr, std::string* error);

    double LastEncodeMs() const;
    const std::string& BackendName() const;  // "amf" / "videotoolbox" / (将来 "nvenc", "mft")
    const std::string& UsageName() const;
    ...
};
```

#### macOS VideoToolbox バックエンド (`platform/mac/video_encoder_vt.mm`)
1. **セッション初期化 (`VTCompressionSessionCreate`)**
   - コーデック: `kCMVideoCodecType_HEVC`
   - エンコーダ指定: `kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder = kCFBooleanTrue`（ソフトウェアフォールバックで CPU を食いつぶすより、失敗時は現行通り可逆差分モードへ自動フォールバックする設計に揃える）
   - 低遅延プロパティ:
     - `kVTCompressionPropertyKey_RealTime = kCFBooleanTrue`
     - `kVTCompressionPropertyKey_AllowFrameReordering = kCFBooleanFalse`（B フレーム禁止・1 入力 1 出力）
     - `kVTCompressionPropertyKey_ExpectedFrameRate = fps`
     - `kVTCompressionPropertyKey_AverageBitRate = bitrateMbps * 1000000`
     - `kVTCompressionPropertyKey_DataRateLimits`（瞬間スパイク抑制のため平均の 1.5〜2 倍を 1 秒窓で設定）
     - `kVTCompressionPropertyKey_ProfileLevel = kVTProfileLevel_HEVC_Main_AutoLevel`
     - 色空間（QVDP 仕様準拠の BT.709 limited range）:
       - `kVTCompressionPropertyKey_ColorPrimaries = kCVImageBufferColorPrimaries_ITU_R_709_2`
       - `kVTCompressionPropertyKey_TransferFunction = kCVImageBufferTransferFunction_ITU_R_709_2`
       - `kVTCompressionPropertyKey_YCbCrMatrix = kCVImageBufferYCbCrMatrix_ITU_R_709_2`
2. **同期的な 1 入力 1 出力エンコード**
   - `forceIdr` 時は `frameProperties` に `kVTEncodeFrameOptionKey_ForceKeyFrame = kCFBooleanTrue` を設定。
   - `VTCompressionSessionEncodeFrameWithOutputHandler`（またはコールバック + `VTCompressionSessionCompleteFrames`）で 1 フレーム完了を待ち、現行 AMF の `Encode()` と同じ同期インターフェースで返す。
   - `Encode(bgra, stride, ...)` 経路では内部の `CVPixelBufferPool` から BGRA バッファを借りて `memcpy` し、`EncodeGpuFrame` と同じ経路に流す（これにより macOS でも `--synthetic --video hevc` や `test_video_encoder` がそのまま動く）。
3. **HVCC → Annex-B 変換（`vellum_core` の `annexb.cpp` に追加）**
   - VideoToolbox が出力する `CMSampleBuffer` は **HVCC（4 バイト長プレフィックス付き NALU）** であり、VPS/SPS/PPS は `CMVideoFormatDescriptionGetHEVCParameterSetAtIndex` から別途取得する必要がある。
   - 変換ロジック（`ConvertHvccToAnnexB`）を OS 非依存の純粋関数として `pc/src/annexb.cpp` に実装し、`pc/tests/test_annexb.cpp` で単体テストする:
     - キーフレーム（IDR）時: `[00 00 00 01] VPS + [00 00 00 01] SPS + [00 00 00 01] PPS` を先頭に付与。
     - 各 NALU の長さフィールド（`nalUnitHeaderLength`、通常 4 バイト）を `00 00 00 01` スタートコードへ置換。
     - 既存の `IsHevcIdrAccessUnit()` で IDR 判定して `isIdr` を返す。

#### Windows 側の拡張性（将来改良への布石）
- `VideoEncoder` の `Impl` 選択をファクトリ化し、Windows では現行の `AMF` を最優先で試行する。
- 将来 NVIDIA GPU や Intel GPU 向けに `video_encoder_nvenc.cpp` / `video_encoder_mft.cpp` を追加する際も、`SessionScreen` 側を一切変更せずに差し替えられる構造にする。

---

### 3.5 macOS 仮想ディスプレイの扱い

Windows では外部ドライバ（`Virtual-Display-Driver`）を手動導入している。macOS では以下の **2 段階併用設計** とする。

1. **フェーズ M1〜M2（基本対応・安全確実）**
   - 既存の物理ディスプレイ、または `BetterDisplay` 等の既存ツールで作った仮想ディスプレイをそのまま `ScreenCaptureKit` でキャプチャする。
   - OS アップデート耐性が高く、最小コストで実用化できる。
2. **フェーズ M4（改良機能・アプリ内仮想ディスプレイ生成）**
   - macOS の `CGVirtualDisplay`（CoreGraphics の非公開だが広く使われている Objective-C API）を動的ルックアップ（`NSClassFromString(@"CGVirtualDisplay")`）で呼び出す `VirtualDisplayManager` をオプション機能として追加する。
   - Quest 接続時に指定解像度（例: 2560×1440 @ 120Hz、HiDPI オプション付き）の仮想モニタを最大 3 枚自動生成し、切断・終了時に自動破棄する。
   - 非公開 API が将来の macOS で使えなくなった場合は、起動を止めずに自動で「既存モニタ選択モード」へフォールバックする。

---

### 3.6 `gui_core` と macOS GUI アプリ（`Vellum.app`）

#### `gui_core` の軽微なクロスプラットフォーム改良
現行の `pc/gui/gui_core.h` / `gui_core.cpp` はほぼそのまま macOS でも動くが、以下の 2 点だけ抽象化する。
1. **`IsExecutableFile(path)`**:
   - Windows: 現行通り通常ファイルかつ拡張子が `.exe`（大文字小文字無視）。
   - macOS: 通常ファイルかつ実行権限ビット（`S_IXUSR | S_IXGRP | S_IXOTH`）が立っていること（拡張子チェックなし）。
2. **既定の `adb` 検索パス**:
   - Windows: `PATH` → `C:\ADB\adb.exe`
   - macOS: `PATH` → `~/Library/Android/sdk/platform-tools/adb` → `/opt/homebrew/bin/adb` → `/usr/local/bin/adb`

#### macOS GUI（`pc/gui/mac/` → `Vellum.app`）
- **構成**: AppKit（Objective-C++ または Swift + C++ ブリッジ）による **メニューバー常駐アプリ（`LSUIElement = YES` 相当、または通常ウィンドウ＋メニューバーアイコン）**。
- **機能（Windows 版 `vellum.exe` とパリティを確保）**:
  - サーバー開始 / 停止（`ServerRunner` を直接リンクしてインプロセス実行）
  - モニタ選択（フェーズ 9 の複数選択チェックリストを見据えた UI）
  - 映像モード（HEVC 動画 / 可逆差分）とビットレート設定
  - 接続方式: USB（`127.0.0.1` + `adb reverse`） / Wi-Fi（`getifaddrs` で列挙したプライベート IPv4 を `FilterPrivateLanAddresses` で絞り込んで選択）
  - 「Quest に接続」ワンクリックボタン（`posix_spawn` で `adb` をシェル非経由実行し、`adb reverse` / `setprop` / `am start` を実行）
  - リアルタイム統計表示（接続状態、mode、fps、RTT、遅延、送信帯域）とログ表示
  - 設定保存: `~/Library/Application Support/vellum/settings.ini`（`gui_core` の INI 形式を完全共有）
- **macOS 固有の権限とパッケージング**:
  - `Info.plist` に以下を明記:
    - `NSScreenCaptureUsageDescription`: 画面を Quest 3S へ転送するために画面収録権限が必要な旨を説明
    - `NSLocalNetworkUsageDescription`: Wi-Fi 接続と LAN 探索（UDP 9631 / TCP 9631）のためにローカルネットワーク権限が必要な旨を説明
  - 画面収録権限が未付与の状態で開始を押した場合、macOS のシステム設定を開くガイドダイアログを表示する。

---

### 3.7 フェーズ 9（マルチモニタ）・フェーズ 10（音声転送）との整合

今回の Win/Mac 抽象化は、既存のロードマップ（`docs/tasks.md`）の残りフェーズとも自然に噛み合うように設計する。

- **フェーズ 9（マルチモニタ S4〜S7）**:
  - `SessionScreen` はすでに画面単位で独立しているため、macOS でもモニタごとに `SCStream` + `VTCompressionSession` を 1 組ずつ持つだけで `--capture 0,1,2` がそのまま動く。
  - Quest 側（S4〜S5）の実装は OS 非依存なので、一度実装すれば Win/Mac 両方でマルチモニタが使える。
- **フェーズ 10（オーディオ転送）**:
  - 音声キャプチャインターフェース `AudioSource`（PCM 48kHz stereo 出力）を同じ `platform/` 層に置く前提とする:
    - Windows: WASAPI ループバック（`IAudioClient` + `AUDCLNT_STREAMFLAGS_LOOPBACK`）
    - macOS: `ScreenCaptureKit` の音声出力（`SCStreamConfiguration.capturesAudio = YES`）または CoreAudio Process Tap（macOS 14.2+）
  - これにより、将来の音声機能追加時もプロトコル・Quest 側（AAudio）は 1 系統で済む。

---

## 4. ディレクトリ構成とビルドシステム（CMake）

既存の `pc/` をベースに、最小限のファイル移動で整理する。

```text
pc/
├── CMakeLists.txt              # WIN32 / APPLE 分岐（Mac では OBJCXX 有効化）
├── src/
│   ├── main.cpp                # CLI エントリ（シグナル処理のみ OS 分岐）
│   ├── protocol.{h,cpp}        # [共通] vellum_core
│   ├── tiles.{h,cpp}           # [共通] vellum_core
│   ├── encoder.{h,cpp}         # [共通] vellum_core (LZ4)
│   ├── annexb.{h,cpp}          # [共通] vellum_core (+ ConvertHvccToAnnexB)
│   ├── address.{h,cpp}         # [共通] vellum_core
│   ├── discovery.{h,cpp}       # [共通] vellum_core
│   ├── multi_screen.{h,cpp}    # [共通] vellum_core
│   ├── video_session.{h,cpp}   # [共通] vellum_core
│   ├── gpu_surface.h           # [共通] 新規（GPU ハンドル抽象化）
│   ├── frame_source.{h,cpp}    # [共通] 合成・PNG ソース + 抽象インターフェース
│   ├── session_screen.{h,cpp}  # [共通] 画面単位セッションループ
│   ├── server_runner.{h,cpp}   # [共通] サーバー本体
│   ├── server.{h,cpp}          # [共通ロジック] + net_socket 経由
│   ├── discovery_responder.{h,cpp} # [共通ロジック] + net_socket 経由
│   ├── video_encoder.h         # [共通インターフェース]
│   └── platform/
│       ├── net_socket.h        # ソケット抽象化ヘッダ
│       ├── os_util.h           # ホスト名・タイマー/QoS・プロセス実行補助
│       ├── win/
│       │   ├── net_socket_win.cpp
│       │   ├── os_util_win.cpp
│       │   ├── capture_source_win.cpp   # 現行 capture_source.cpp を移動
│       │   └── video_encoder_amf.cpp    # 現行 video_encoder.cpp を移動
│       └── mac/
│           ├── net_socket_posix.cpp
│           ├── os_util_mac.mm
│           ├── capture_source_mac.mm    # ScreenCaptureKit
│           ├── video_encoder_vt.mm      # VideoToolbox HEVC
│           └── virtual_display_mac.mm   # (M4) CGVirtualDisplay
├── gui/
│   ├── CMakeLists.txt          # WIN32: vellum.exe / APPLE: Vellum.app
│   ├── gui_core.{h,cpp}        # [共通] 設定 INI・adb 解析・LAN IP
│   ├── win/
│   │   ├── main_window.cpp     # 現行 Win32 GUI
│   │   ├── app.rc
│   │   └── app.manifest
│   └── mac/
│       ├── main_mac.mm         # AppKit メニューバーアプリ
│       ├── Info.plist.in
│       └── Vellum.entitlements
└── tests/
    └── ...                     # Win / Mac 両方で ctest 実行可能
```

### macOS ビルドコマンド（想定）
```bash
cmake -S pc -B pc/build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build pc/build
ctest --test-dir pc/build --output-on-failure
```
- リンクする macOS フレームワーク: `Foundation`, `CoreGraphics`, `CoreMedia`, `CoreVideo`, `VideoToolbox`, `ScreenCaptureKit`, `SystemConfiguration`, `AppKit`（GUI のみ）。
- Windows 側の既存ビルドコマンド（`cmake -S pc -B pc/build -G "Visual Studio 17 2022" -A x64`）はそのまま維持する。

---

## 5. 段階的な実装計画

Windows 版の動作を一切壊さずに進めるため、以下の 5 段階で実装する。

| 段階 | 内容 | 完了条件（検証方法） |
| --- | --- | --- |
| **M0: プラットフォーム分離（Win のみリファクタ）** | `net_socket` / `os_util` / `gpu_surface.h` を導入し、Windows 固有コードを `platform/win/` へ移動。`ConvertHvccToAnnexB` を `annexb.cpp` に追加。 | Windows で既存の全 `ctest` が通り、実機 Quest 3S で単一画面・HEVC/可逆・GUI が回帰なく動く。 |
| **M1: macOS コア＋CLI（合成・PNG・可逆モード）** | `CMakeLists.txt` の `APPLE` 対応、`net_socket_posix.cpp`、`os_util_mac.mm` を実装し、macOS で `vellum-server --synthetic` と全単体テストを通す。 | macOS 上で `ctest` が全件 PASS し、Mac → Quest 3S で合成パターンを可逆転送・LAN 探索できる。 |
| **M2: macOS 実画面キャプチャ＋VideoToolbox HEVC** | `capture_source_mac.mm`（ScreenCaptureKit）と `video_encoder_vt.mm`（VideoToolbox ゼロコピー HEVC）を実装。 | Mac 実画面（Retina / 120Hz）を Quest 3S に HEVC 動画モードで低遅延転送でき、文字の可読性と色空間（BT.709）が Windows 版と同等。 |
| **M3: macOS メニューバー GUI（`Vellum.app`）** | `gui_core` のクロスプラットフォーム調整と `pc/gui/mac/`（AppKit メニューバー常駐 UI、USB/Wi-Fi 接続、adb 自動実行、権限ガイド）を実装。 | `Vellum.app` からボタン 1 つで Quest 3S に接続・配信開始・停止・統計確認ができる。 |
| **M4: 仮想ディスプレイ & 拡張** | macOS 向け `CGVirtualDisplay` 統合（フォールバック付き）、およびフェーズ 9（Quest 側マルチモニタ S4〜S7）・フェーズ 10（WASAPI / ScreenCaptureKit 音声転送）へ接続。 | 物理モニタを増やさず Mac 上に仮想ディスプレイを生成して Quest 3S で作業できる。 |

---

## 6. 主なリスクと対策

| リスク | 影響 | 対策 |
| --- | --- | --- |
| **macOS 画面収録・ローカルネットワーク権限の拒否** | キャプチャ失敗・LAN 探索無応答 | 起動時に `CGPreflightScreenCaptureAccess()` を確認し、未許可時は理由とシステム設定への誘導を明示。開発時の署名変更で権限がリセットされないよう、固定のローカル署名または ad-hoc の運用手順をドキュメント化。 |
| **VideoToolbox の色空間・レンジずれ** | 文字のコントラスト低下・白飛び/黒潰れ | `ColorPrimaries` / `TransferFunction` / `YCbCrMatrix` を BT.709 に明示設定し、既存の `P1_lines`（グレー階調）と `debug.vellum.probe` で Windows 版と画素値を比較検証する。 |
| **Retina 2x 解像度による 16M ピクセル上限超過** | 5K/6K 環境でキャプチャが `kUnavailable` になる | まず上限チェックで安全に弾き、ログに理由を出す。必要に応じてキャプチャ時のターゲット解像度指定（例: 2560×1440 仮想ディスプレイ推奨）を案内する。 |
| **`CGVirtualDisplay` の将来 macOS での仕様変更** | 仮想モニタ自動生成が動かなくなる | 動的ルックアップ（`NSClassFromString`）で疎結合にし、失敗時は既存モニタ/BetterDisplay 利用へ自動フォールバックする。 |
| **M0 リファクタによる Windows 回帰** | 現行の安定版が壊れる | M0 を独立コミットとして切り出し、Windows で `ctest`＋Quest 実機確認を完了してから M1 に進む。 |
