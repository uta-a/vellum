#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "tiles.h"

// GPU テクスチャを直接エンコーダに渡す経路（動画モード、フェーズ5）でだけ使う。ポインタとして
// 受け渡すだけなので、このヘッダでは前方宣言だけにして d3d11.h への依存は持ち込まない
struct ID3D11Device;
struct ID3D11Texture2D;

// 画面内容の出どころ。「連番画像」「合成パターン」「実モニタのキャプチャ」の 3 種類。
// いずれも BGRA8（PC 側キャプチャと同じ並び）の width*height*4 バイトを返す。

namespace qvdp {

// キャプチャ由来の統計。前回 TakeCaptureStats を呼んでからの累計
struct CaptureStats {
    size_t arrivedFrames = 0;   // Windows.Graphics.Capture から届いたフレーム数
    size_t readbacks = 0;       // staging テクスチャから読み戻した回数
    double readbackMs = 0.0;    // 読み戻しにかかった時間の合計（コピー発行から Unmap まで）
    double readbackMaxMs = 0.0;
    size_t fullReadbacks = 0;   // readbacks のうち、変化領域を使わず画面全体を読み戻した回数
};

// 直前の Frame で読み戻したフレームの時刻（キャプチャのみ）。どちらも steady_clock
struct FrameTiming {
    // Direct3D11CaptureFrame.SystemRelativeTime（QPC 基準）を steady_clock に直したもの。
    // 実測では FrameArrived より数 ms 後の時刻になることがある（合成の表示予定時刻とみられる）
    std::chrono::steady_clock::time_point captured;
    // FrameArrived が呼ばれた時刻
    std::chrono::steady_clock::time_point arrived;
};

// ソースが今の内容を送れるか
enum class SourceState {
    kReady,        // Frame の内容を送ってよい
    kUnavailable,  // 一時的に送れない（モニタが外れた、画面サイズが上限を超えた等）
    kFailed,       // 復旧できない。呼び出し側は終了する
};

class FrameSource {
public:
    virtual ~FrameSource() = default;

    // frameIndex 番目の画面内容を返す。参照は次の Frame 呼び出しまで有効。
    // キャプチャでは呼び出しの後に Width()/Height() が変わることがある（解像度変更）
    virtual const std::vector<uint8_t>& Frame(int frameIndex) = 0;

    // 直前の Frame 呼び出しで内容が更新された可能性があれば true。
    // false なら前回の Frame と同じバイト列なので、呼び出し側は差分検出を省いてよい
    virtual bool Updated() const { return true; }

    // 直前の Frame 呼び出しで内容が変わりうる範囲（画素）。分かれば rects に入れて true。
    // false なら範囲は不明で、呼び出し側は画面全体を比べる。範囲外は前回の Frame と同じバイト列
    virtual bool DirtyRects(std::vector<PixelRect>* rects) const {
        (void)rects;
        return false;
    }

    // true なら新しいフレームが届いたときだけ内容が変わる（キャプチャ）。呼び出し側は
    // WaitForFrame で到着を待ち、届いたら直ちに Frame を呼ぶ。false なら一定周期で Frame を呼ぶ
    virtual bool FrameDriven() const { return false; }

    // 新しいフレームが届く、Wake が呼ばれる、ソースの状態が変わる（モニタが外れた等）、
    // deadline に達する、のいずれかまで待つ。FrameDriven() が false のソースはすぐ戻る
    virtual void WaitForFrame(std::chrono::steady_clock::time_point deadline) { (void)deadline; }

    // WaitForFrame を起こす。別スレッド（受信スレッドの再送要求など）から呼んでよい
    virtual void Wake() {}

    // 直前の Frame 呼び出し後の状態。kReady 以外のとき、Frame の内容と Width()/Height() は
    // 最後に送れた画面のまま。理由は StateReason() に英語 1 行で入る（ログ用）
    virtual SourceState State() const { return SourceState::kReady; }
    virtual std::string StateReason() const { return std::string(); }

    // 直前の Frame 呼び出しで新しいフレームを読み戻したなら、その時刻を入れて true。
    // キャプチャ以外と、新しいフレームがなかったときは false
    virtual bool LastFrameTiming(FrameTiming* timing) const {
        (void)timing;
        return false;
    }

    // キャプチャの統計を取り出して累計を 0 に戻す。キャプチャ以外は false
    virtual bool TakeCaptureStats(CaptureStats* stats) {
        (void)stats;
        return false;
    }

    // 動画モード（--video hevc）の間かどうかを切り替える。true の間、対応するソース
    // （CaptureSource）は Frame() で CPU への読み戻しをせず、GpuTexture() で返す GPU テクスチャの
    // 更新だけを行う（Updated()/DirtyRects() は動かない）。対応しないソースは無視する。
    // false に戻したときは、次の Frame() で CPU の内容を今の画面で読み直す
    // （動画モード中に更新していない古い内容を返さない）
    virtual void SetVideoMode(bool enabled) { (void)enabled; }

    // GPU 上でエンコーダに直接渡すためのデバイス。対応しない・まだ開けていなければ nullptr。
    // 呼び出し側はこれで得たデバイスで VideoEncoder を初期化する（InitDX11 を合わせるため）
    virtual ID3D11Device* GpuDevice() const { return nullptr; }

    // GpuDevice() が返すデバイスを作り直す（デバイスロスト復帰等）たびに進む番号。対応しなければ 0
    // のまま。呼び出し側はこれが変わったら VideoEncoder を作り直す（古いデバイスを指したままにしない）
    virtual uint64_t GpuDeviceGeneration() const { return 0; }

    // SetVideoMode(true) の間、直前までに読み戻した画面を持つ GPU テクスチャ（GpuDevice() 上、
    // BGRA8）。まだ 1 枚も読めていなければ nullptr。ポインタの有効期間は次の Frame() 呼び出しまで
    // （ソースが所有する）
    virtual ID3D11Texture2D* GpuTexture() const { return nullptr; }

    int Width() const { return width_; }
    int Height() const { return height_; }

protected:
    int width_ = 0;
    int height_ = 0;
};

// PNG 連番。ファイル名昇順に読み、1 フレームで 1 枚進める（末尾まで行ったら先頭に戻る）
// 画像はすべて起動時に展開しておく。ループ中のデコードで送信間隔が揺れるのを避けるため
std::unique_ptr<FrameSource> OpenDirectorySource(const std::string& dir, int width, int height,
                                                 std::string* error);

// 合成パターンのシナリオ。変化率が大きく異なるものを並べてある
enum class SyntheticScenario {
    kIdle,    // 時計の秒だけが変わる。数タイル
    kTyping,  // 時計 + カーソル行にテキストが増えていく。十数タイル
    kWindow,  // 時計 + 矩形が移動する。数十タイル
    kFull,    // 画面全体のグラデーションが動く。全タイル
    kBurst,   // 3 秒ごとに kFull 相当と kTyping 相当を交互に繰り返す（HEVC の急な変化率テスト用）
};

bool ParseSyntheticScenario(const std::string& name, SyntheticScenario* scenario);
const char* SyntheticScenarioName(SyntheticScenario scenario);

std::unique_ptr<FrameSource> OpenSyntheticSource(int width, int height, SyntheticScenario scenario);

// --- 実モニタのキャプチャ（Windows.Graphics.Capture。capture_source.cpp） ---

struct MonitorInfo {
    std::string deviceName;  // "\\.\DISPLAY1" など（GDI のデバイス名）
    // そのモニタの安定した識別子（screen_list に載せる。docs/protocol.md「複数画面」）。
    // DisplayConfigGetDeviceInfo の monitorDevicePath を MakeMonitorKey で整えたもの。取れなければ
    // deviceName（再起動で変わりうる）。ListMonitors だけが埋める
    std::string key;
    int width = 0;           // 現在の表示モードのピクセル数（回転後の向き）
    int height = 0;
    bool primary = false;
};

// 接続中のモニタを列挙する。index 0 は必ず主モニタで、残りは EnumDisplayMonitors の順
bool ListMonitors(std::vector<MonitorInfo>* monitors, std::string* error);

// 送れる画面サイズの上限。1 辺 maxDimension 以下かつ width*height が maxPixels 以下
struct CaptureLimits {
    int maxDimension = 0;
    int64_t maxPixels = 0;
};

// ListMonitors の monitorIndex 番目をキャプチャする。
// 画面サイズはモニタの解像度で決まる。起動時に limits を超えていれば失敗し、
// 解像度変更で超えたときは State() が kUnavailable になる（そのフレームは読み戻さない）。
// モニタが外れたら、起動時に index から決まったデバイス名のモニタが戻るまで 2 秒ごとに探して
// 開き直す（別のモニタには切り替えない）。D3D デバイスを失ったら作り直す。
// 最初のフレームが届くまで最大 1 秒待ってから返す。
// useDirtyRegions なら WGC の変化領域に重なるタイルだけを読み戻して比べる（Windows 11 24H2 以降）。
// 変化領域に含まれない変化は、最後に画面全体を読んでから 5 秒以内に（画面が止まっていても）
// 画面全体を読み直して拾う。それまでは古いまま残りうる
std::unique_ptr<FrameSource> OpenCaptureSource(int monitorIndex, bool captureCursor,
                                               bool useDirtyRegions, const CaptureLimits& limits,
                                               std::string* error);

}  // namespace qvdp
