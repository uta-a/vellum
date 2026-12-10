#pragma once

// プラットフォーム非依存の GPU デバイス / フレームハンドル表現。
// FrameSource（capture_source）と VideoEncoder の間でゼロコピー受け渡しを行うために使い、
// 共通コア（SessionScreen 等）へ D3D11 や CoreVideo のヘッダ依存を持ち込まない。

namespace qvdp {

enum class GpuBackend {
    kNone,           // CPU バッファのみ（合成パターン・PNG・読み戻しフォールバック）
    kD3D11,          // Windows: device = ID3D11Device*, frame = ID3D11Texture2D* (BGRA8)
    kCVPixelBuffer,  // macOS:   device = nullptr,       frame = CVPixelBufferRef (BGRA8)
};

struct GpuDeviceHandle {
    GpuBackend backend = GpuBackend::kNone;
    void* native = nullptr;

    bool Valid() const { return backend != GpuBackend::kNone; }
};

struct GpuFrameHandle {
    GpuBackend backend = GpuBackend::kNone;
    void* native = nullptr;

    bool Valid() const { return backend != GpuBackend::kNone && native != nullptr; }
};

}  // namespace qvdp
