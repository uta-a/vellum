#include "video_encoder.h"

// windows.h の min/max マクロが std::min/std::max とぶつかるので止める
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <d3d11.h>

#include <winrt/base.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>

#include "annexb.h"

// AMD AMF の公開ヘッダ（third_party/amf、MIT）。third_party のコードなので /W4 の対象外にし、
// 内部の相対 include（core/components が互いを "../core/X.h" 等で参照する）は
// third_party/amf/amf/public/include を include ディレクトリに追加して素直に解決させる
#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
#include "core/Factory.h"
#include "core/Version.h"
#include "components/VideoConverter.h"
#include "components/VideoEncoderHEVC.h"
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

// AMF のヘッダは AMF_RESULT 等の一部を除き namespace amf {} の中にある。AMF 公式のサンプルと
// 同じく、このファイル全体で amf:: を省略する
using namespace amf;

namespace qvdp {
namespace {

// SubmitInput → QueryOutput を待つ間、応答がなければ壊れているとみなして諦めるまでの時間。
// 低遅延モードでは通常 1 フレームぶん未満で返るはずなので、十分大きい値にしてある
constexpr auto kSubmitTimeout = std::chrono::seconds(2);

// component に input を送り、対応する出力を 1 個取り出すまで低遅延モードでループで待つ。
// SubmitInput が AMF_INPUT_FULL/AMF_NEED_MORE_INPUT を返す間は QueryOutput で詰まりを解消する。
// 戻り値が AMF_OK なら *outData に出力（呼び出し側が Release すること）を入れる
AMF_RESULT SubmitAndWaitForOutput(amf::AMFComponent* component, amf::AMFSurface* input,
                                  amf::AMFData** outData) {
    const auto deadline = std::chrono::steady_clock::now() + kSubmitTimeout;
    for (;;) {
        const AMF_RESULT submitResult = component->SubmitInput(input);
        if (submitResult == AMF_OK) {
            break;
        }
        if (submitResult != AMF_INPUT_FULL && submitResult != AMF_NEED_MORE_INPUT) {
            return submitResult;
        }
        amf::AMFData* drained = nullptr;
        component->QueryOutput(&drained);
        if (drained != nullptr) {
            drained->Release();
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return AMF_FAIL;
        }
    }
    for (;;) {
        amf::AMFData* data = nullptr;
        const AMF_RESULT queryResult = component->QueryOutput(&data);
        if (queryResult == AMF_OK && data != nullptr) {
            *outData = data;
            return AMF_OK;
        }
        if (data != nullptr) {
            data->Release();
        }
        if (queryResult != AMF_REPEAT) {
            return queryResult;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return AMF_FAIL;
        }
    }
}

}  // namespace

struct VideoEncoder::Impl {
    ~Impl();

    bool Init(int widthIn, int heightIn, int fpsIn, int bitrateMbps, std::string* error,
             ID3D11Device* sharedDevice);
    bool Encode(const uint8_t* bgra, size_t stride, bool forceIdr, std::vector<uint8_t>* out,
               bool* isIdr, std::string* error);
    bool EncodeTexture(ID3D11Texture2D* texture, bool forceIdr, std::vector<uint8_t>* out,
                       bool* isIdr, std::string* error);

    bool LoadRuntime(std::string* error);
    bool CreateDevice(std::string* error);
    bool CreateInputSurface(std::string* error);
    bool CreateEncoderComponent(std::string* error);
    bool CreateConverter(std::string* error);
    bool TryInitEncoder(AMF_SURFACE_FORMAT format, std::string* error);
    void ConfigureEncoderStaticProperties(bool peakVbr, bool enableIntraRefresh,
                                          amf_int64* outPeakBits, amf_int64* outIntraRefreshCtbs);
    bool UploadBgra(const uint8_t* bgra, size_t stride, std::string* error);
    // input を（必要なら VideoConverter で変換してから）エンコーダへ送り、出力を 1 個取り出して
    // out に詰める。Encode()/EncodeTexture() の共通の後半部分
    bool EncodeSurface(amf::AMFSurface* input, bool forceIdr, std::vector<uint8_t>* out,
                       bool* isIdr, std::string* error,
                       std::chrono::steady_clock::time_point encodeStart);

    HMODULE amfModule = nullptr;
    amf::AMFFactory* factory = nullptr;  // DLL 内のシングルトン。Release は要らない
    amf::AMFContextPtr context;
    amf::AMFComponentPtr converter;
    amf::AMFComponentPtr encoder;
    amf::AMFSurfacePtr inputSurface;  // BGRA を包む DX11 サーフェス。フレームごとに内容だけ書き換えて再利用する

    winrt::com_ptr<ID3D11Device> device;
    winrt::com_ptr<ID3D11DeviceContext> deviceContext;
    winrt::com_ptr<ID3D11Texture2D> inputTexture;
    // Init() に渡された、CaptureSource 等と共有する DX11 デバイス（EncodeTexture 用）。
    // 所有権はこちらにはない（参照カウントだけ device に足す）。nullptr なら自前のデバイスを作る
    ID3D11Device* externalDevice = nullptr;

    int width = 0;
    int height = 0;
    int fps = 1;
    int64_t bitrateBits = 0;
    bool usedConverter = false;
    std::string usageName;
    double lastEncodeMs = 0.0;
    int64_t frameCount = 0;
    bool hasStartTime = false;
    std::chrono::steady_clock::time_point ptsOrigin{};
    amf_pts lastPts = -1;
};

VideoEncoder::Impl::~Impl() {
    // amfrt64.dll を FreeLibrary する前に、DLL 内のオブジェクトを持つ AMF スマートポインタを
    // すべて明示的に手放す（メンバのデストラクタが自動で走る順序に委ねると、FreeLibrary の後で
    // Release が呼ばれて落ちる恐れがあるため、この関数の中で完全に片付ける）
    if (encoder != nullptr) {
        encoder->Terminate();
        encoder = nullptr;
    }
    if (converter != nullptr) {
        converter->Terminate();
        converter = nullptr;
    }
    inputSurface = nullptr;
    if (context != nullptr) {
        context->Terminate();
        context = nullptr;
    }
    factory = nullptr;
    inputTexture = nullptr;
    deviceContext = nullptr;
    device = nullptr;
    if (amfModule != nullptr) {
        FreeLibrary(amfModule);
        amfModule = nullptr;
    }
}

bool VideoEncoder::Impl::LoadRuntime(std::string* error) {
    amfModule = LoadLibraryExW(L"amfrt64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (amfModule == nullptr) {
        *error = "amfrt64.dll not found (requires an AMD graphics driver with AMF support)";
        return false;
    }

    // GetProcAddress の戻り値（FARPROC）を関数ポインタへキャストするのは Win32 の定石だが、
    // MSVC の /W4 は「関数ポインタ間の変換」を C4191 で警告するので、この 2 行だけ抑止する
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4191)
#endif
    const auto queryVersionFn = reinterpret_cast<AMFQueryVersion_Fn>(
        GetProcAddress(amfModule, AMF_QUERY_VERSION_FUNCTION_NAME));
    const auto initFn =
        reinterpret_cast<AMFInit_Fn>(GetProcAddress(amfModule, AMF_INIT_FUNCTION_NAME));
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
    if (queryVersionFn == nullptr || initFn == nullptr) {
        *error = "amfrt64.dll is missing AMFQueryVersion/AMFInit";
        return false;
    }

    amf_uint64 runtimeVersion = 0;
    if (queryVersionFn(&runtimeVersion) != AMF_OK) {
        *error = "AMFQueryVersion failed";
        return false;
    }
    std::printf("video_encoder: amfrt64.dll version %llu.%llu.%llu.%llu (built against %d.%d.%d.%d)\n",
               static_cast<unsigned long long>(AMF_GET_MAJOR_VERSION(runtimeVersion)),
               static_cast<unsigned long long>(AMF_GET_MINOR_VERSION(runtimeVersion)),
               static_cast<unsigned long long>(AMF_GET_SUBMINOR_VERSION(runtimeVersion)),
               static_cast<unsigned long long>(AMF_GET_BUILD_VERSION(runtimeVersion)),
               AMF_VERSION_MAJOR, AMF_VERSION_MINOR, AMF_VERSION_RELEASE, AMF_VERSION_BUILD_NUM);
    std::fflush(stdout);

    const AMF_RESULT initResult = initFn(AMF_FULL_VERSION, &factory);
    if (initResult != AMF_OK || factory == nullptr) {
        char message[64];
        std::snprintf(message, sizeof(message), "AMFInit failed (AMF_RESULT=%d)",
                      static_cast<int>(initResult));
        *error = message;
        return false;
    }

    const AMF_RESULT contextResult = factory->CreateContext(&context);
    if (contextResult != AMF_OK) {
        char message[64];
        std::snprintf(message, sizeof(message), "AMFFactory::CreateContext failed (AMF_RESULT=%d)",
                      static_cast<int>(contextResult));
        *error = message;
        return false;
    }
    return true;
}

bool VideoEncoder::Impl::CreateDevice(std::string* error) {
    if (externalDevice != nullptr) {
        // 呼び出し側（CaptureSource）のデバイスをそのまま使う。参照カウントだけ足す
        // （所有権は呼び出し側のまま）。immediate context も共有する
        device.copy_from(externalDevice);
        externalDevice->GetImmediateContext(deviceContext.put());
        // AMF が同じ immediate context をドライバ内部のスレッドから使っても壊れないよう、
        // 共有デバイスではマルチスレッド保護を明示的に有効にする（AMF のサンプルと同じ）
        winrt::com_ptr<ID3D10Multithread> multithread = device.try_as<ID3D10Multithread>();
        if (multithread) {
            multithread->SetMultithreadProtected(TRUE);
        }
    } else {
        const HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr,
                                             0, D3D11_SDK_VERSION, device.put(), nullptr,
                                             deviceContext.put());
        if (FAILED(hr)) {
            char message[64];
            std::snprintf(message, sizeof(message), "D3D11CreateDevice failed: 0x%08x",
                          static_cast<uint32_t>(hr));
            *error = message;
            return false;
        }
    }
    const AMF_RESULT initDx11Result = context->InitDX11(device.get());
    if (initDx11Result != AMF_OK) {
        char message[64];
        std::snprintf(message, sizeof(message), "AMFContext::InitDX11 failed (AMF_RESULT=%d)",
                      static_cast<int>(initDx11Result));
        *error = message;
        return false;
    }
    return true;
}

bool VideoEncoder::Impl::CreateInputSurface(std::string* error) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(width);
    desc.Height = static_cast<UINT>(height);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DYNAMIC;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    // D3D11 は Dynamic テクスチャに SHADER_RESOURCE 以外のバインドフラグを許さない
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const HRESULT hr = device->CreateTexture2D(&desc, nullptr, inputTexture.put());
    if (FAILED(hr)) {
        char message[64];
        std::snprintf(message, sizeof(message), "CreateTexture2D(input) failed: 0x%08x",
                      static_cast<uint32_t>(hr));
        *error = message;
        return false;
    }

    const AMF_RESULT surfaceResult =
        context->CreateSurfaceFromDX11Native(inputTexture.get(), &inputSurface, nullptr);
    if (surfaceResult != AMF_OK) {
        char message[64];
        std::snprintf(message, sizeof(message), "CreateSurfaceFromDX11Native failed (AMF_RESULT=%d)",
                      static_cast<int>(surfaceResult));
        *error = message;
        return false;
    }
    return true;
}

bool VideoEncoder::Impl::CreateEncoderComponent(std::string* error) {
    const AMF_RESULT res = factory->CreateComponent(context, AMFVideoEncoder_HEVC, &encoder);
    if (res != AMF_OK) {
        char message[64];
        std::snprintf(message, sizeof(message), "CreateComponent(HEVC) failed (AMF_RESULT=%d)",
                      static_cast<int>(res));
        *error = message;
        return false;
    }
    return true;
}

bool VideoEncoder::Impl::CreateConverter(std::string* error) {
    const AMF_RESULT createResult = factory->CreateComponent(context, AMFVideoConverter, &converter);
    if (createResult != AMF_OK) {
        char message[64];
        std::snprintf(message, sizeof(message), "CreateComponent(VideoConverter) failed (AMF_RESULT=%d)",
                      static_cast<int>(createResult));
        *error = message;
        return false;
    }
    converter->SetProperty(AMF_VIDEO_CONVERTER_MEMORY_TYPE, static_cast<amf_int64>(AMF_MEMORY_DX11));
    converter->SetProperty(AMF_VIDEO_CONVERTER_OUTPUT_FORMAT, static_cast<amf_int64>(AMF_SURFACE_NV12));
    // studio(limited) range の BT.709
    converter->SetProperty(AMF_VIDEO_CONVERTER_COLOR_PROFILE,
                           static_cast<amf_int64>(AMF_VIDEO_CONVERTER_COLOR_PROFILE_709));
    const AMF_RESULT initResult = converter->Init(AMF_SURFACE_BGRA, width, height);
    if (initResult != AMF_OK) {
        char message[64];
        std::snprintf(message, sizeof(message), "VideoConverter::Init failed (AMF_RESULT=%d)",
                      static_cast<int>(initResult));
        *error = message;
        return false;
    }
    return true;
}

// USAGE 以外の、直前で決めた bitrate/fps に依らない静的・動的プロパティ。Init() の直前に毎回
// 設定し直す（Terminate() 後に Init() をやり直す度にここを通す）
void VideoEncoder::Impl::ConfigureEncoderStaticProperties(bool peakVbr, bool enableIntraRefresh,
                                                          amf_int64* outPeakBits,
                                                          amf_int64* outIntraRefreshCtbs) {
    encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_PROFILE,
                         static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_PROFILE_MAIN));
    // FRAMESIZE を先に設定してから INTRA_REFRESH 等を構成する（ドライバ側の範囲検証対策）
    encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_FRAMESIZE, AMFConstructSize(width, height));

    // VBV は最大 16 フレーム分かつ 0.5 秒分以内・AMF の有効上限 100 Mbit 以下へ収める
    constexpr amf_int64 kVbvFrames = 16;
    constexpr amf_int64 kMaxPeakBits = 200'000'000;
    constexpr amf_int64 kMinVbvBits = 1'000'000;
    constexpr amf_int64 kMaxVbvBits = 100'000'000;
    const amf_int64 targetBits = std::max<amf_int64>(1'000'000, bitrateBits);
    const amf_int64 peakBits =
        peakVbr ? std::max(targetBits, std::min<amf_int64>(targetBits * 2, kMaxPeakBits))
                : targetBits;
    if (peakBits > 40'000'000) {
        // Main Tier (L5.1=40Mbps) を超えるピークを扱うときは High Tier を要求（非対応なら無視）
        encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_TIER,
                             static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_TIER_HIGH));
    }
    const amf_int64 vbvFramesBits = (peakBits / fps) * kVbvFrames;
    const amf_int64 vbvHalfSecBits = peakBits / 2;
    const amf_int64 vbvBits = std::clamp<amf_int64>(
        std::max<amf_int64>(targetBits / 4, std::min(vbvFramesBits, vbvHalfSecBits)),
        kMinVbvBits, kMaxVbvBits);

    encoder->SetProperty(
        AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD,
        static_cast<amf_int64>(peakVbr
                                   ? AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD_PEAK_CONSTRAINED_VBR
                                   : AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD_CBR));
    encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_TARGET_BITRATE, targetBits);
    encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_PEAK_BITRATE, peakBits);
    encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_VBV_BUFFER_SIZE, vbvBits);
    encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_INITIAL_VBV_BUFFER_FULLNESS,
                         static_cast<amf_int64>(64));
    // フィラー送出・厳格 HRD・エンコーダ内部フレームスキップを抑止し、急変時の劣化や取りこぼしを防ぐ
    encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_FILLER_DATA_ENABLE, false);
    encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_ENFORCE_HRD, false);
    encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_SKIP_FRAME_ENABLE, false);
    encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_DE_BLOCKING_FILTER_DISABLE, false);

    if (peakVbr) {
        encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET,
                             static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET_BALANCED));
        // 解像度に対するビットレート余裕に応じて MAX_QP を調整する（低ビットレート Wi-Fi 時の
        // 帯域超過を防ぎつつ、50Mbps 以上の高ビットレート時は文字のブロック崩れを抑える）
        const double pixels =
            std::max(1.0, static_cast<double>(width) * static_cast<double>(height));
        const double bitsPerPixelPerSec = static_cast<double>(targetBits) / pixels;
        amf_int64 maxQpI = 28;
        amf_int64 maxQpP = 30;
        if (bitsPerPixelPerSec < 10.0) {
            maxQpI = 38;
            maxQpP = 42;
        } else if (bitsPerPixelPerSec < 18.0) {
            maxQpI = 32;
            maxQpP = 34;
        }
        encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_MIN_QP_I, static_cast<amf_int64>(14));
        encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_MAX_QP_I, maxQpI);
        encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_MIN_QP_P, static_cast<amf_int64>(14));
        encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_MAX_QP_P, maxQpP);
    }

    // サイクリック Intra Refresh: 約 60 フレームで画面全体（64x64 CTB）を一巡リフレッシュし、
    // IDR のような遅延スパイクなしで劣化ブロックの居座りを防ぐ
    amf_int64 intraRefreshCtbs = 0;
    if (enableIntraRefresh) {
        const amf_int64 ctbCols = (width + 63) / 64;
        const amf_int64 ctbRows = (height + 63) / 64;
        const amf_int64 totalCtbs = std::max<amf_int64>(1, ctbCols * ctbRows);
        constexpr amf_int64 kIntraRefreshCycleFrames = 60;
        intraRefreshCtbs = std::max<amf_int64>(
            1, (totalCtbs + kIntraRefreshCycleFrames - 1) / kIntraRefreshCycleFrames);
    }
    if (encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_INTRA_REFRESH_NUM_CTBS_PER_SLOT,
                             intraRefreshCtbs) != AMF_OK) {
        intraRefreshCtbs = 0;
    }

    // HEVC は B フレームを作らない。GOP / IDR 周期ともに無限（0）にして、不要な周期 I フレーム
    // スパイクを抑えつつ Encode(forceIdr=true) のときだけ IDR を出す
    encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_GOP_SIZE, static_cast<amf_int64>(0));
    if (outPeakBits != nullptr) {
        *outPeakBits = peakBits;
    }
    if (outIntraRefreshCtbs != nullptr) {
        *outIntraRefreshCtbs = intraRefreshCtbs;
    }
    // HEVC は元々 B フレームを作らない。IDR 周期は無限（0）にして、Encode(forceIdr=true) の
    // ときだけ FORCE_PICTURE_TYPE で IDR を要求する
    encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_NUM_GOPS_PER_IDR, static_cast<amf_int64>(0));
    encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_MAX_NUM_REFRAMES, static_cast<amf_int64>(1));
    // IDR には毎回 VPS/SPS/PPS を付ける
    encoder->SetProperty(
        AMF_VIDEO_ENCODER_HEVC_HEADER_INSERTION_MODE,
        static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_HEADER_INSERTION_MODE_IDR_ALIGNED));
    // VUI: BT.709 limited(studio) range
    encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_COLOR_PRIMARIES,
                         static_cast<amf_int64>(AMF_COLOR_PRIMARIES_BT709));
    encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_TRANSFER_CHARACTERISTIC,
                         static_cast<amf_int64>(AMF_COLOR_TRANSFER_CHARACTERISTIC_BT709));
    encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_MATRIX_COEFF,
                         static_cast<amf_int64>(AMF_COLOR_MATRIX_COEFF_BT_709));
    encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_FULL_RANGE_COLOR,
                         static_cast<amf_int64>(AMF_VIDEO_ENCODER_HEVC_NOMINAL_RANGE_STUDIO));
    encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_FRAMERATE,
                         AMFConstructRate(static_cast<amf_uint32>(fps), 1));
}

bool VideoEncoder::Impl::TryInitEncoder(AMF_SURFACE_FORMAT format, std::string* error) {
    struct InitAttempt {
        AMF_VIDEO_ENCODER_HEVC_USAGE_ENUM usage;
        const char* name;
        bool peakVbr;
        bool intraRefresh;
    };
    const InitAttempt attempts[] = {
        {AMF_VIDEO_ENCODER_HEVC_USAGE_ULTRA_LOW_LATENCY, "ultra_low_latency", true, true},
        {AMF_VIDEO_ENCODER_HEVC_USAGE_ULTRA_LOW_LATENCY, "ultra_low_latency", true, false},
        {AMF_VIDEO_ENCODER_HEVC_USAGE_ULTRA_LOW_LATENCY, "ultra_low_latency", false, false},
        {AMF_VIDEO_ENCODER_HEVC_USAGE_LOW_LATENCY, "low_latency", true, true},
        {AMF_VIDEO_ENCODER_HEVC_USAGE_LOW_LATENCY, "low_latency", true, false},
        {AMF_VIDEO_ENCODER_HEVC_USAGE_LOW_LATENCY, "low_latency", false, false},
    };
    AMF_RESULT lastResult = AMF_FAIL;
    for (const InitAttempt& attempt : attempts) {
        // 前の試行で設定したプロパティが次へ漏れないよう、毎回新しいエンコーダコンポーネントを作る
        if (encoder != nullptr) {
            encoder->Terminate();
            encoder = nullptr;
        }
        if (!CreateEncoderComponent(error)) {
            return false;
        }
        encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_USAGE, static_cast<amf_int64>(attempt.usage));
        amf_int64 peakBits = 0;
        amf_int64 intraCtbs = 0;
        ConfigureEncoderStaticProperties(attempt.peakVbr, attempt.intraRefresh, &peakBits,
                                         &intraCtbs);
        const AMF_RESULT res = encoder->Init(format, width, height);
        if (res == AMF_OK) {
            usageName = attempt.name;
            std::printf(
                "video_encoder: HEVC usage=%s format=%s rc=%s peak=%lldMbps intra_refresh=%lld\n",
                attempt.name, format == AMF_SURFACE_BGRA ? "BGRA" : "NV12",
                attempt.peakVbr ? "peak_vbr" : "cbr",
                static_cast<long long>(peakBits / 1'000'000),
                static_cast<long long>(intraCtbs));
            std::fflush(stdout);
            return true;
        }
        std::printf(
            "video_encoder: HEVC usage=%s rc=%s intra=%d init failed (AMF_RESULT=%d); trying "
            "fallback\n",
            attempt.name, attempt.peakVbr ? "peak_vbr" : "cbr", attempt.intraRefresh ? 1 : 0,
            static_cast<int>(res));
        std::fflush(stdout);
        lastResult = res;
    }
    char message[96];
    std::snprintf(message, sizeof(message), "HEVC encoder Init failed for format=%s (last AMF_RESULT=%d)",
                 format == AMF_SURFACE_BGRA ? "BGRA" : "NV12", static_cast<int>(lastResult));
    *error = message;
    return false;
}

bool VideoEncoder::Impl::Init(int widthIn, int heightIn, int fpsIn, int bitrateMbps,
                              std::string* error, ID3D11Device* sharedDevice) {
    width = widthIn;
    height = heightIn;
    fps = fpsIn > 0 ? fpsIn : 1;
    bitrateBits = static_cast<int64_t>(bitrateMbps) * 1'000'000;
    externalDevice = sharedDevice;

    if (!LoadRuntime(error)) {
        return false;
    }
    if (!CreateDevice(error)) {
        return false;
    }
    if (!CreateInputSurface(error)) {
        return false;
    }
    if (!CreateEncoderComponent(error)) {
        return false;
    }

    std::string bgraError;
    if (TryInitEncoder(AMF_SURFACE_BGRA, &bgraError)) {
        usedConverter = false;
        std::printf("video_encoder: HEVC encoder accepts BGRA directly (no VideoConverter)\n");
        std::fflush(stdout);
        return true;
    }
    std::printf("video_encoder: HEVC encoder rejected BGRA directly (%s); converting via VideoConverter\n",
               bgraError.c_str());
    std::fflush(stdout);

    if (!CreateConverter(error)) {
        return false;
    }
    if (!TryInitEncoder(AMF_SURFACE_NV12, error)) {
        return false;
    }
    usedConverter = true;
    return true;
}

bool VideoEncoder::Impl::UploadBgra(const uint8_t* bgra, size_t stride, std::string* error) {
    D3D11_MAPPED_SUBRESOURCE mapped{};
    const HRESULT hr =
        deviceContext->Map(inputTexture.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
    if (FAILED(hr)) {
        char message[64];
        std::snprintf(message, sizeof(message), "Map(inputTexture) failed: 0x%08x",
                      static_cast<uint32_t>(hr));
        *error = message;
        return false;
    }
    const size_t rowBytes = static_cast<size_t>(width) * 4;
    const uint8_t* src = bgra;
    uint8_t* dst = static_cast<uint8_t*>(mapped.pData);
    for (int y = 0; y < height; ++y) {
        std::memcpy(dst, src, rowBytes);
        src += stride;
        dst += mapped.RowPitch;
    }
    deviceContext->Unmap(inputTexture.get(), 0);
    return true;
}

bool VideoEncoder::Impl::Encode(const uint8_t* bgra, size_t stride, bool forceIdr,
                                std::vector<uint8_t>* out, bool* isIdr, std::string* error) {
    if (!UploadBgra(bgra, stride, error)) {
        out->clear();
        *isIdr = false;
        return false;
    }
    const auto encodeStart = std::chrono::steady_clock::now();
    return EncodeSurface(inputSurface, forceIdr, out, isIdr, error, encodeStart);
}

bool VideoEncoder::Impl::EncodeTexture(ID3D11Texture2D* texture, bool forceIdr,
                                       std::vector<uint8_t>* out, bool* isIdr, std::string* error) {
    out->clear();
    *isIdr = false;
    if (externalDevice == nullptr) {
        *error = "EncodeTexture requires Init() with a shared D3D11 device";
        return false;
    }
    if (texture == nullptr) {
        *error = "EncodeTexture: texture is null";
        return false;
    }
    const auto encodeStart = std::chrono::steady_clock::now();

    // 呼び出し側（CaptureSource）が持つテクスチャをそのまま包む。CPU 読み戻しは行わない
    amf::AMFSurfacePtr wrapped;
    const AMF_RESULT wrapResult = context->CreateSurfaceFromDX11Native(texture, &wrapped, nullptr);
    if (wrapResult != AMF_OK) {
        char message[80];
        std::snprintf(message, sizeof(message),
                      "CreateSurfaceFromDX11Native(capture texture) failed (AMF_RESULT=%d)",
                      static_cast<int>(wrapResult));
        *error = message;
        return false;
    }
    return EncodeSurface(wrapped, forceIdr, out, isIdr, error, encodeStart);
}

bool VideoEncoder::Impl::EncodeSurface(amf::AMFSurface* input, bool forceIdr,
                                       std::vector<uint8_t>* out, bool* isIdr, std::string* error,
                                       std::chrono::steady_clock::time_point encodeStart) {
    // 失敗したときに呼び出し前の内容が残らないよう、Encode()/EncodeTexture() のどちらからでも消す
    out->clear();
    *isIdr = false;
    amf::AMFSurface* encodeInput = input;
    amf::AMFSurfacePtr convertedSurface;  // usedConverter のときだけ使う（RAII で Release される）
    if (usedConverter) {
        amf::AMFData* convertedData = nullptr;
        const AMF_RESULT convertResult = SubmitAndWaitForOutput(converter, input, &convertedData);
        if (convertResult != AMF_OK) {
            char message[64];
            std::snprintf(message, sizeof(message), "VideoConverter failed (AMF_RESULT=%d)",
                          static_cast<int>(convertResult));
            *error = message;
            return false;
        }
        convertedSurface = amf::AMFSurfacePtr(convertedData);
        convertedData->Release();
        if (convertedSurface == nullptr) {
            *error = "VideoConverter output is not an AMFSurface";
            return false;
        }
        encodeInput = convertedSurface;
    }

    // per-submission property。使い回すサーフェスなので、フレームごとに明示的に上書きする
    encodeInput->SetProperty(
        AMF_VIDEO_ENCODER_HEVC_FORCE_PICTURE_TYPE,
        static_cast<amf_int64>(forceIdr ? AMF_VIDEO_ENCODER_HEVC_PICTURE_TYPE_IDR
                                        : AMF_VIDEO_ENCODER_HEVC_PICTURE_TYPE_NONE));
    // 実経過時間（100ns 単位、単調増加・1ms〜1s クランプ）を PTS として渡し、
    // 可変フレームレートや静止リファイン（33ms 間隔）の VBV 回復が正確に働くようにする
    if (!hasStartTime) {
        ptsOrigin = encodeStart;
        hasStartTime = true;
    }
    const amf_pts elapsed100ns = static_cast<amf_pts>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(encodeStart - ptsOrigin).count() / 100);
    constexpr amf_pts kMinPtsStep = 10'000;        // 1 ms
    constexpr amf_pts kMaxPtsStep = 10'000'000;    // 1 s
    amf_pts pts = 0;
    amf_pts duration = AMF_SECOND / fps;
    if (lastPts >= 0) {
        const amf_pts delta = std::clamp<amf_pts>(elapsed100ns - lastPts, kMinPtsStep, kMaxPtsStep);
        pts = lastPts + delta;
        duration = delta;
    }
    lastPts = pts;
    encodeInput->SetPts(pts);
    encodeInput->SetDuration(duration);
    ++frameCount;

    amf::AMFData* encodedData = nullptr;
    const AMF_RESULT encodeResult = SubmitAndWaitForOutput(encoder, encodeInput, &encodedData);
    if (encodeResult != AMF_OK) {
        char message[64];
        std::snprintf(message, sizeof(message), "HEVC encoder failed (AMF_RESULT=%d)",
                      static_cast<int>(encodeResult));
        *error = message;
        return false;
    }
    amf::AMFBufferPtr buffer(encodedData);
    encodedData->Release();
    if (buffer == nullptr) {
        *error = "HEVC encoder output is not an AMFBuffer";
        return false;
    }

    lastEncodeMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                              encodeStart)
                       .count();

    const uint8_t* bytes = static_cast<const uint8_t*>(buffer->GetNative());
    const size_t size = buffer->GetSize();
    out->assign(bytes, bytes + size);

    std::vector<NalUnit> units;
    if (SplitAnnexBNalUnits(out->data(), out->size(), &units)) {
        *isIdr = ContainsHevcIdr(units);
    }
    return true;
}

VideoEncoder::VideoEncoder() : impl_(new Impl()) {}

VideoEncoder::~VideoEncoder() {
    delete impl_;
}

bool VideoEncoder::Init(int width, int height, int fps, int bitrateMbps, std::string* error,
                        GpuDeviceHandle sharedDevice) {
    ID3D11Device* d3dDevice = nullptr;
    if (sharedDevice.Valid()) {
        if (sharedDevice.backend != GpuBackend::kD3D11 || sharedDevice.native == nullptr) {
            *error = "unsupported GPU backend for AMF encoder";
            return false;
        }
        d3dDevice = static_cast<ID3D11Device*>(sharedDevice.native);
    }
    return impl_->Init(width, height, fps, bitrateMbps, error, d3dDevice);
}

bool VideoEncoder::Encode(const uint8_t* bgra, size_t stride, bool forceIdr,
                         std::vector<uint8_t>* out, bool* isIdr, std::string* error) {
    return impl_->Encode(bgra, stride, forceIdr, out, isIdr, error);
}

bool VideoEncoder::EncodeGpuFrame(GpuFrameHandle frame, bool forceIdr, std::vector<uint8_t>* out,
                                  bool* isIdr, std::string* error) {
    if (!frame.Valid() || frame.backend != GpuBackend::kD3D11) {
        *error = "invalid or unsupported GPU frame handle for AMF encoder";
        return false;
    }
    return impl_->EncodeTexture(static_cast<ID3D11Texture2D*>(frame.native), forceIdr, out, isIdr,
                                error);
}

double VideoEncoder::LastEncodeMs() const {
    return impl_->lastEncodeMs;
}

bool VideoEncoder::UsedVideoConverter() const {
    return impl_->usedConverter;
}

const std::string& VideoEncoder::UsageName() const {
    return impl_->usageName;
}

}  // namespace qvdp
