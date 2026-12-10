#import <CoreFoundation/CoreFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <VideoToolbox/VideoToolbox.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "annexb.h"
#include "video_encoder.h"

// macOS VideoToolbox（VTCompressionSession）によるハードウェア低遅延 HEVC エンコーダ。
// - B フレーム無効・RealTime・BT.709 limited range を指定し、1 入力 1 出力で同期エンコードする
// - 出力（HVCC）は vellum_core の ConvertHvccToAnnexB() で HEVC Annex-B へ変換する

namespace qvdp {

struct VideoEncoder::Impl {
    VTCompressionSessionRef session = nullptr;
    CVPixelBufferPoolRef pixelBufferPool = nullptr;
    int width = 0;
    int height = 0;
    int fps = 60;
    int64_t frameIndex = 0;
    bool hasPtsOrigin = false;
    std::chrono::steady_clock::time_point ptsOrigin{};
    int64_t lastPtsUs = -1;
    double lastEncodeMs = 0.0;
    std::string usageName;

    ~Impl() { Shutdown(); }

    void Shutdown() {
        if (session != nullptr) {
            VTCompressionSessionInvalidate(session);
            CFRelease(session);
            session = nullptr;
        }
        if (pixelBufferPool != nullptr) {
            CVPixelBufferPoolRelease(pixelBufferPool);
            pixelBufferPool = nullptr;
        }
        hasPtsOrigin = false;
        lastPtsUs = -1;
        usageName.clear();
    }

    bool Init(int w, int h, int targetFps, int bitrateMbps, std::string* error,
              GpuDeviceHandle sharedDevice) {
        if (sharedDevice.Valid() && sharedDevice.backend != GpuBackend::kCVPixelBuffer) {
            *error = "unsupported GPU backend for VideoToolbox encoder";
            return false;
        }
        Shutdown();

        width = w;
        height = h;
        fps = std::max(1, targetFps);
        frameIndex = 0;

        CFMutableDictionaryRef encoderSpec = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks,
            &kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(encoderSpec,
                             kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder,
                             kCFBooleanTrue);

        CFMutableDictionaryRef srcAttrs = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks,
            &kCFTypeDictionaryValueCallBacks);
        const int pixelFmt = kCVPixelFormatType_32BGRA;
        CFNumberRef cfFmt = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &pixelFmt);
        CFDictionarySetValue(srcAttrs, kCVPixelBufferPixelFormatTypeKey, cfFmt);
        CFRelease(cfFmt);

        const OSStatus createStatus = VTCompressionSessionCreate(
            kCFAllocatorDefault, width, height, kCMVideoCodecType_HEVC, encoderSpec, srcAttrs,
            kCFAllocatorDefault, nullptr, nullptr, &session);
        CFRelease(encoderSpec);
        CFRelease(srcAttrs);
        if (createStatus != noErr || session == nullptr) {
            *error = "VTCompressionSessionCreate(HEVC) failed: " + std::to_string(createStatus);
            return false;
        }

        // 低遅延・Bフレーム禁止・オンデマンド IDR（自動キーフレーム挿入を抑止）
        VTSessionSetProperty(session, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
        VTSessionSetProperty(session, kVTCompressionPropertyKey_AllowFrameReordering,
                             kCFBooleanFalse);
        VTSessionSetProperty(session, kVTCompressionPropertyKey_ProfileLevel,
                             kVTProfileLevel_HEVC_Main_AutoLevel);

        const int maxKeyInterval = 0;
        CFNumberRef cfKeyInt =
            CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &maxKeyInterval);
        VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxKeyFrameInterval, cfKeyInt);
        CFRelease(cfKeyInt);

        CFNumberRef cfFps = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &fps);
        VTSessionSetProperty(session, kVTCompressionPropertyKey_ExpectedFrameRate, cfFps);
        CFRelease(cfFps);

        const int64_t avgBitrate =
            std::max<int64_t>(1000000ll, static_cast<int64_t>(bitrateMbps) * 1000000ll);
        CFNumberRef cfBitrate = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &avgBitrate);
        VTSessionSetProperty(session, kVTCompressionPropertyKey_AverageBitRate, cfBitrate);
        CFRelease(cfBitrate);

        // スクロールや急変時のバーストを吸収するため、1 秒窓の上限を平均の 2 倍（最大 200Mbps、
        // ただし平均ビットレート未満には落とさない）に設定
        const int64_t peakBitrate =
            std::max<int64_t>(avgBitrate, std::min<int64_t>(avgBitrate * 2, 200000000ll));
        const int64_t peakBytesPerSec = peakBitrate / 8;
        const double limitDurationSec = 1.0;
        CFNumberRef cfPeakBytes =
            CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &peakBytesPerSec);
        CFNumberRef cfLimitSec =
            CFNumberCreate(kCFAllocatorDefault, kCFNumberDoubleType, &limitDurationSec);
        const void* limitValues[2] = {cfPeakBytes, cfLimitSec};
        CFArrayRef dataRateLimits =
            CFArrayCreate(kCFAllocatorDefault, limitValues, 2, &kCFTypeArrayCallBacks);
        const OSStatus drlStatus =
            VTSessionSetProperty(session, kVTCompressionPropertyKey_DataRateLimits, dataRateLimits);
        if (drlStatus != noErr) {
            std::fprintf(stderr, "video_encoder: DataRateLimits ignored (OSStatus=%d)\n",
                         static_cast<int>(drlStatus));
        }
        CFRelease(dataRateLimits);
        CFRelease(cfPeakBytes);
        CFRelease(cfLimitSec);

        // BT.709 VUI タグ（docs/protocol.md 色空間仕様）
        VTSessionSetProperty(session, kVTCompressionPropertyKey_ColorPrimaries,
                             kCVImageBufferColorPrimaries_ITU_R_709_2);
        VTSessionSetProperty(session, kVTCompressionPropertyKey_TransferFunction,
                             kCVImageBufferTransferFunction_ITU_R_709_2);
        VTSessionSetProperty(session, kVTCompressionPropertyKey_YCbCrMatrix,
                             kCVImageBufferYCbCrMatrix_ITU_R_709_2);

        const OSStatus prepStatus = VTCompressionSessionPrepareToEncodeFrames(session);
        if (prepStatus != noErr) {
            *error = "VTCompressionSessionPrepareToEncodeFrames failed: " +
                     std::to_string(prepStatus);
            Shutdown();
            return false;
        }

        // CPU BGRA 入力用のプール（--synthetic / --dir / テスト用）
        CFMutableDictionaryRef poolAttrs = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks,
            &kCFTypeDictionaryValueCallBacks);
        CFNumberRef cfW = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &width);
        CFNumberRef cfH = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &height);
        CFNumberRef cfPoolFmt = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &pixelFmt);
        CFDictionaryRef ioSurfaceProps = CFDictionaryCreate(
            kCFAllocatorDefault, nullptr, nullptr, 0, &kCFTypeDictionaryKeyCallBacks,
            &kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(poolAttrs, kCVPixelBufferWidthKey, cfW);
        CFDictionarySetValue(poolAttrs, kCVPixelBufferHeightKey, cfH);
        CFDictionarySetValue(poolAttrs, kCVPixelBufferPixelFormatTypeKey, cfPoolFmt);
        CFDictionarySetValue(poolAttrs, kCVPixelBufferIOSurfacePropertiesKey, ioSurfaceProps);
        const CVReturn poolStatus =
            CVPixelBufferPoolCreate(kCFAllocatorDefault, nullptr, poolAttrs, &pixelBufferPool);
        CFRelease(ioSurfaceProps);
        CFRelease(cfW);
        CFRelease(cfH);
        CFRelease(cfPoolFmt);
        CFRelease(poolAttrs);
        if (poolStatus != kCVReturnSuccess || pixelBufferPool == nullptr) {
            *error = "CVPixelBufferPoolCreate failed: " + std::to_string(poolStatus);
            Shutdown();
            return false;
        }

        usageName = "videotoolbox_realtime";
        return true;
    }

    bool EncodePixelBuffer(CVPixelBufferRef pixelBuffer, bool forceIdr, std::vector<uint8_t>* out,
                           bool* isIdr, std::string* error) {
        if (session == nullptr || pixelBuffer == nullptr) {
            *error = "VideoToolbox encoder not initialized";
            return false;
        }
        out->clear();
        *isIdr = false;

        const auto start = std::chrono::steady_clock::now();
        CFMutableDictionaryRef frameProps = nullptr;
        if (forceIdr) {
            frameProps = CFDictionaryCreateMutable(kCFAllocatorDefault, 1,
                                                   &kCFTypeDictionaryKeyCallBacks,
                                                   &kCFTypeDictionaryValueCallBacks);
            CFDictionarySetValue(frameProps, kVTEncodeFrameOptionKey_ForceKeyFrame, kCFBooleanTrue);
        }

        // 実経過時間（マイクロ秒、1ms〜1s クランプ）を PTS にして DataRateLimits の 1 秒窓が
        // 可変フレームレート・静止リファインでも実時間と一致するようにする
        if (!hasPtsOrigin) {
            ptsOrigin = start;
            hasPtsOrigin = true;
        }
        const int64_t elapsedUs =
            std::chrono::duration_cast<std::chrono::microseconds>(start - ptsOrigin).count();
        constexpr int64_t kMinPtsStepUs = 1000;
        constexpr int64_t kMaxPtsStepUs = 1000000;
        int64_t ptsUs = 0;
        int64_t durUs = 1000000 / std::max(1, fps);
        if (lastPtsUs >= 0) {
            const int64_t delta =
                std::clamp<int64_t>(elapsedUs - lastPtsUs, kMinPtsStepUs, kMaxPtsStepUs);
            ptsUs = lastPtsUs + delta;
            durUs = delta;
        }
        lastPtsUs = ptsUs;
        ++frameIndex;
        const CMTime pts = CMTimeMake(ptsUs, 1000000);
        const CMTime dur = CMTimeMake(durUs, 1000000);

        __block bool gotFrame = false;
        __block OSStatus callbackStatus = noErr;
        __block std::vector<uint8_t> encodedAu;
        __block std::string convertErr;

        const OSStatus encStatus = VTCompressionSessionEncodeFrameWithOutputHandler(
            session, pixelBuffer, pts, dur, frameProps, nullptr,
            ^(OSStatus status, VTEncodeInfoFlags /*flags*/, CMSampleBufferRef sampleBuffer) {
                callbackStatus = status;
                if (status != noErr || sampleBuffer == nullptr ||
                    !CMSampleBufferDataIsReady(sampleBuffer)) {
                    return;
                }

                // CoreMedia 規約: attachments 未存在または NotSync != kCFBooleanTrue ならキーフレーム
                bool keyframe = true;
                CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, false);
                if (attachments != nullptr && CFArrayGetCount(attachments) > 0) {
                    CFDictionaryRef dict =
                        static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(attachments, 0));
                    if (dict != nullptr &&
                        CFDictionaryGetValue(dict, kCMSampleAttachmentKey_NotSync) == kCFBooleanTrue) {
                        keyframe = false;
                    }
                }

                std::vector<NalUnit> paramSets;
                CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(sampleBuffer);
                int nalLenSize = 4;
                if (fmt != nullptr) {
                    size_t psCount = 0;
                    if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(
                            fmt, 0, nullptr, nullptr, &psCount, &nalLenSize) == noErr &&
                        keyframe) {
                        for (size_t i = 0; i < psCount; ++i) {
                            const uint8_t* psPtr = nullptr;
                            size_t psSize = 0;
                            if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(
                                    fmt, i, &psPtr, &psSize, nullptr, nullptr) == noErr &&
                                psPtr != nullptr && psSize > 0) {
                                paramSets.push_back({psPtr, psSize});
                            }
                        }
                    }
                }

                CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sampleBuffer);
                if (block == nullptr) {
                    convertErr = "missing CMBlockBuffer";
                    return;
                }
                const size_t totalLen = CMBlockBufferGetDataLength(block);
                std::vector<uint8_t> hvcc(totalLen);
                if (CMBlockBufferCopyDataBytes(block, 0, totalLen, hvcc.data()) != kCMBlockBufferNoErr) {
                    convertErr = "CMBlockBufferCopyDataBytes failed";
                    return;
                }
                if (!ConvertHvccToAnnexB(hvcc.data(), hvcc.size(),
                                         static_cast<size_t>(std::max(1, nalLenSize)), paramSets,
                                         &encodedAu)) {
                    convertErr = "ConvertHvccToAnnexB failed";
                    return;
                }
                gotFrame = true;
            });

        if (frameProps != nullptr) {
            CFRelease(frameProps);
        }
        if (encStatus != noErr) {
            *error = "VTCompressionSessionEncodeFrame failed: " + std::to_string(encStatus);
            return false;
        }
        const OSStatus completeStatus = VTCompressionSessionCompleteFrames(session, pts);

        lastEncodeMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                .count();

        if (completeStatus != noErr || callbackStatus != noErr || !gotFrame) {
            *error = !convertErr.empty()
                         ? convertErr
                         : ("VideoToolbox output failed: " +
                            std::to_string(completeStatus != noErr ? completeStatus : callbackStatus));
            return false;
        }

        std::vector<NalUnit> units;
        SplitAnnexBNalUnits(encodedAu.data(), encodedAu.size(), &units);
        *isIdr = ContainsHevcIdr(units);
        *out = std::move(encodedAu);
        return true;
    }

    bool EncodeCpu(const uint8_t* bgra, size_t stride, bool forceIdr, std::vector<uint8_t>* out,
                   bool* isIdr, std::string* error) {
        const size_t rowBytes = static_cast<size_t>(width) * 4;
        if (bgra == nullptr || stride < rowBytes) {
            *error = "invalid BGRA input buffer or stride";
            return false;
        }
        if (pixelBufferPool == nullptr) {
            *error = "CVPixelBufferPool unavailable";
            return false;
        }
        CVPixelBufferRef buf = nullptr;
        if (CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pixelBufferPool, &buf) !=
                kCVReturnSuccess ||
            buf == nullptr) {
            *error = "CVPixelBufferPoolCreatePixelBuffer failed";
            return false;
        }
        if (CVPixelBufferLockBaseAddress(buf, 0) != kCVReturnSuccess) {
            CVPixelBufferRelease(buf);
            *error = "CVPixelBufferLockBaseAddress failed";
            return false;
        }
        uint8_t* dst = static_cast<uint8_t*>(CVPixelBufferGetBaseAddress(buf));
        const size_t dstStride = CVPixelBufferGetBytesPerRow(buf);
        const bool copyOk = (dst != nullptr && dstStride >= rowBytes);
        if (copyOk) {
            for (int y = 0; y < height; ++y) {
                std::memcpy(dst + static_cast<size_t>(y) * dstStride,
                            bgra + static_cast<size_t>(y) * stride, rowBytes);
            }
        }
        CVPixelBufferUnlockBaseAddress(buf, 0);
        if (!copyOk) {
            CVPixelBufferRelease(buf);
            *error = "invalid CVPixelBuffer base address or stride";
            return false;
        }

        const bool ok = EncodePixelBuffer(buf, forceIdr, out, isIdr, error);
        CVPixelBufferRelease(buf);
        return ok;
    }
};

VideoEncoder::VideoEncoder() : impl_(new Impl()) {}
VideoEncoder::~VideoEncoder() { delete impl_; }

bool VideoEncoder::Init(int width, int height, int fps, int bitrateMbps, std::string* error,
                        GpuDeviceHandle sharedDevice) {
    return impl_->Init(width, height, fps, bitrateMbps, error, sharedDevice);
}

bool VideoEncoder::Encode(const uint8_t* bgra, size_t stride, bool forceIdr,
                          std::vector<uint8_t>* out, bool* isIdr, std::string* error) {
    return impl_->EncodeCpu(bgra, stride, forceIdr, out, isIdr, error);
}

bool VideoEncoder::EncodeGpuFrame(GpuFrameHandle frame, bool forceIdr, std::vector<uint8_t>* out,
                                  bool* isIdr, std::string* error) {
    if (!frame.Valid() || frame.backend != GpuBackend::kCVPixelBuffer) {
        *error = "invalid or unsupported GPU frame handle for VideoToolbox";
        return false;
    }
    return impl_->EncodePixelBuffer(static_cast<CVPixelBufferRef>(frame.native), forceIdr, out,
                                    isIdr, error);
}

double VideoEncoder::LastEncodeMs() const { return impl_->lastEncodeMs; }
bool VideoEncoder::UsedVideoConverter() const { return false; }
const std::string& VideoEncoder::UsageName() const { return impl_->usageName; }

}  // namespace qvdp
