#import <ColorSync/ColorSync.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "frame_source.h"
#include "multi_screen.h"

// macOS 13+ ScreenCaptureKit ベースの画面キャプチャ実装（docs/cross-platform-design.md）。
// - 動画モード時は IOSurface バックド CVPixelBufferRef を CPU コピーなしで VideoToolbox へ渡す
// - 可逆モード時は CVPixelBuffer を読み取り専用ロックして BGRA8 配列へコピーする

namespace qvdp {
namespace {

using Clock = std::chrono::steady_clock;

std::string DisplayUuidKey(CGDirectDisplayID displayId) {
    CFUUIDRef uuid = CGDisplayCreateUUIDFromDisplayID(displayId);
    if (uuid == nullptr) {
        return "DISPLAY-" + std::to_string(displayId);
    }
    CFStringRef str = CFUUIDCreateString(kCFAllocatorDefault, uuid);
    CFRelease(uuid);
    if (str == nullptr) {
        return "DISPLAY-" + std::to_string(displayId);
    }
    std::string out;
    @autoreleasepool {
        NSString* ns = (__bridge_transfer NSString*)str;
        const char* utf8 = [ns UTF8String];
        if (utf8 != nullptr) {
            out = MakeMonitorKey(utf8);
        }
    }
    return out.empty() ? ("DISPLAY-" + std::to_string(displayId)) : out;
}

bool DisplayPixelDimensions(CGDirectDisplayID displayId, int* width, int* height) {
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(displayId);
    if (mode != nullptr) {
        *width = static_cast<int>(CGDisplayModeGetPixelWidth(mode));
        *height = static_cast<int>(CGDisplayModeGetPixelHeight(mode));
        CGDisplayModeRelease(mode);
        if (*width > 0 && *height > 0) {
            return true;
        }
    }
    *width = static_cast<int>(CGDisplayPixelsWide(displayId));
    *height = static_cast<int>(CGDisplayPixelsHigh(displayId));
    return *width > 0 && *height > 0;
}

bool ExceedsLimits(int w, int h, const CaptureLimits& limits) {
    if (w <= 0 || h <= 0) return true;
    if (limits.maxDimension > 0 && (w > limits.maxDimension || h > limits.maxDimension)) {
        return true;
    }
    if (limits.maxPixels > 0 && static_cast<int64_t>(w) * h > limits.maxPixels) {
        return true;
    }
    return false;
}

bool CopyPixelBufferToBgra(CVPixelBufferRef buf, std::vector<uint8_t>* dst) {
    if (buf == nullptr || dst == nullptr) {
        return false;
    }
    if (CVPixelBufferLockBaseAddress(buf, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
        return false;
    }
    const int bw = static_cast<int>(CVPixelBufferGetWidth(buf));
    const int bh = static_cast<int>(CVPixelBufferGetHeight(buf));
    const uint8_t* src = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(buf));
    const size_t srcStride = CVPixelBufferGetBytesPerRow(buf);
    const size_t dstStride = static_cast<size_t>(bw) * 4;
    bool ok = false;
    if (src != nullptr && bw > 0 && bh > 0 && srcStride >= dstStride) {
        dst->resize(dstStride * static_cast<size_t>(bh));
        for (int y = 0; y < bh; ++y) {
            std::memcpy(dst->data() + static_cast<size_t>(y) * dstStride,
                        src + static_cast<size_t>(y) * srcStride, dstStride);
        }
        ok = true;
    }
    CVPixelBufferUnlockBaseAddress(buf, kCVPixelBufferLock_ReadOnly);
    return ok;
}

}  // namespace
}  // namespace qvdp

@interface VellumStreamOutput : NSObject <SCStreamOutput, SCStreamDelegate>
- (instancetype)initWithCallback:(std::function<void(CVPixelBufferRef)>)frameCb
                   errorCallback:(std::function<void(const std::string&)>)errCb;
- (void)invalidate;
@end

@implementation VellumStreamOutput {
    std::mutex _cbMutex;
    std::function<void(CVPixelBufferRef)> _frameCb;
    std::function<void(const std::string&)> _errCb;
}

- (instancetype)initWithCallback:(std::function<void(CVPixelBufferRef)>)frameCb
                   errorCallback:(std::function<void(const std::string&)>)errCb {
    self = [super init];
    if (self) {
        _frameCb = std::move(frameCb);
        _errCb = std::move(errCb);
    }
    return self;
}

- (void)invalidate {
    std::lock_guard<std::mutex> lock(_cbMutex);
    _frameCb = nullptr;
    _errCb = nullptr;
}

- (void)stream:(SCStream*)stream
    didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
                   ofType:(SCStreamOutputType)type {
    (void)stream;
    if (type != SCStreamOutputTypeScreen || !CMSampleBufferIsValid(sampleBuffer)) {
        return;
    }
    CVPixelBufferRef pixelBuffer = CMSampleBufferGetImageBuffer(sampleBuffer);
    if (pixelBuffer == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(_cbMutex);
    if (_frameCb) {
        _frameCb(pixelBuffer);
    }
}

- (void)stream:(SCStream*)stream didStopWithError:(NSError*)error {
    (void)stream;
    std::lock_guard<std::mutex> lock(_cbMutex);
    if (_errCb) {
        const char* msg = [[error localizedDescription] UTF8String];
        _errCb(msg ? std::string(msg) : "SCStream stopped with error");
    }
}

@end

namespace qvdp {
namespace {

class MacCaptureSource final : public FrameSource {
public:
    MacCaptureSource(CGDirectDisplayID displayId, bool captureCursor, const CaptureLimits& limits)
        : displayId_(displayId), captureCursor_(captureCursor), limits_(limits) {}

    ~MacCaptureSource() override { StopStream(); }

    bool Start(std::string* error) {
        if (!CGPreflightScreenCaptureAccess()) {
            if (error != nullptr) {
                *error = "Screen Recording permission is required (System Settings > Privacy & Security > Screen Recording)";
            }
            return false;
        }

        int w = 0;
        int h = 0;
        if (!DisplayPixelDimensions(displayId_, &w, &h)) {
            if (error != nullptr) *error = "failed to query macOS display dimensions";
            return false;
        }
        if (ExceedsLimits(w, h, limits_)) {
            if (error != nullptr) *error = "display resolution exceeds QVDP limits (max 8192px / 16M pixels)";
            return false;
        }

        width_ = w;
        height_ = h;
        cpuFrame_.assign(static_cast<size_t>(w) * h * 4, 0);

        if (!StartStream(w, h, error)) {
            return false;
        }

        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait_for(lock, std::chrono::seconds(1), [this] { return pendingBuffer_ != nullptr; });
        return true;
    }

    const std::vector<uint8_t>& Frame(int /*frameIndex*/) override {
        updated_ = false;
        CVPixelBufferRef acquired = nullptr;
        Clock::time_point arrivedAt;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (pendingBuffer_ != nullptr) {
                acquired = pendingBuffer_;
                pendingBuffer_ = nullptr;
                arrivedAt = pendingArrived_;
            }
        }

        // 動画 → 可逆へ戻した直後に静止画状態だった場合、保持中の最新 videoBuffer_ を CPU へ読み直す
        if (acquired == nullptr) {
            if (!videoMode_ && needsCpuRefresh_ && videoBuffer_ != nullptr) {
                if (CopyPixelBufferToBgra(videoBuffer_, &cpuFrame_)) {
                    updated_ = true;
                    needsCpuRefresh_ = false;
                }
            }
            return cpuFrame_;
        }

        const int bw = static_cast<int>(CVPixelBufferGetWidth(acquired));
        const int bh = static_cast<int>(CVPixelBufferGetHeight(acquired));
        if (ExceedsLimits(bw, bh, limits_)) {
            CVPixelBufferRelease(acquired);
            std::lock_guard<std::mutex> lock(mutex_);
            state_ = SourceState::kUnavailable;
            stateReason_ = "display resolution exceeds QVDP limits";
            return cpuFrame_;
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);
            state_ = SourceState::kReady;
            stateReason_.clear();
        }
        width_ = bw;
        height_ = bh;
        lastTiming_ = {arrivedAt, arrivedAt};
        hasTiming_ = true;

        if (videoMode_) {
            if (videoBuffer_ != nullptr) {
                CVPixelBufferRelease(videoBuffer_);
            }
            videoBuffer_ = acquired;
            updated_ = true;
            return cpuFrame_;
        }

        const Clock::time_point rbStart = Clock::now();
        const bool copied = CopyPixelBufferToBgra(acquired, &cpuFrame_);
        const double rbMs =
            std::chrono::duration<double, std::milli>(Clock::now() - rbStart).count();
        if (copied) {
            updated_ = true;
            needsCpuRefresh_ = false;
            // CPU モードで解像度が変わった場合に備え、古い GPU バッファは解放しておく
            if (videoBuffer_ != nullptr &&
                (static_cast<int>(CVPixelBufferGetWidth(videoBuffer_)) != width_ ||
                 static_cast<int>(CVPixelBufferGetHeight(videoBuffer_)) != height_)) {
                CVPixelBufferRelease(videoBuffer_);
                videoBuffer_ = nullptr;
            }
            std::lock_guard<std::mutex> lock(mutex_);
            ++stats_.readbacks;
            ++stats_.fullReadbacks;
            stats_.readbackMs += rbMs;
            stats_.readbackMaxMs = std::max(stats_.readbackMaxMs, rbMs);
        }
        CVPixelBufferRelease(acquired);
        return cpuFrame_;
    }

    bool Updated() const override { return updated_; }
    bool FrameDriven() const override { return true; }

    void WaitForFrame(Clock::time_point deadline) override {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait_until(lock, deadline, [this] { return pendingBuffer_ != nullptr || woken_; });
        woken_ = false;
    }

    void Wake() override {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            woken_ = true;
        }
        cv_.notify_all();
    }

    SourceState State() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        return state_;
    }

    std::string StateReason() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        return stateReason_;
    }

    bool LastFrameTiming(FrameTiming* timing) const override {
        if (!updated_ || !hasTiming_) return false;
        *timing = lastTiming_;
        return true;
    }

    bool TakeCaptureStats(CaptureStats* stats) override {
        std::lock_guard<std::mutex> lock(mutex_);
        *stats = stats_;
        stats_ = CaptureStats();
        return true;
    }

    void SetVideoMode(bool enabled) override {
        if (videoMode_ && !enabled) {
            needsCpuRefresh_ = true;
        }
        videoMode_ = enabled;
    }

    GpuDeviceHandle GpuDevice() const override { return {GpuBackend::kCVPixelBuffer, nullptr}; }
    uint64_t GpuDeviceGeneration() const override { return deviceGeneration_; }
    GpuFrameHandle GpuFrame() const override {
        if (!videoMode_ || videoBuffer_ == nullptr ||
            static_cast<int>(CVPixelBufferGetWidth(videoBuffer_)) != width_ ||
            static_cast<int>(CVPixelBufferGetHeight(videoBuffer_)) != height_) {
            return {};
        }
        return {GpuBackend::kCVPixelBuffer, videoBuffer_};
    }

private:
    bool StartStream(int w, int h, std::string* error) {
        @autoreleasepool {
            dispatch_semaphore_t sem = dispatch_semaphore_create(0);
            __block SCShareableContent* content = nil;
            __block NSError* contentErr = nil;
            [SCShareableContent getShareableContentExcludingDesktopWindows:NO
                                                       onScreenWindowsOnly:YES
                                                         completionHandler:^(SCShareableContent* c, NSError* e) {
                                                             content = c;
                                                             contentErr = e;
                                                             dispatch_semaphore_signal(sem);
                                                         }];
            if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC)) != 0 ||
                content == nil) {
                if (error != nullptr) {
                    const char* msg = contentErr ? [[contentErr localizedDescription] UTF8String] : "timeout";
                    *error = std::string("SCShareableContent failed: ") + (msg ? msg : "unknown");
                }
                return false;
            }

            SCDisplay* targetDisplay = nil;
            for (SCDisplay* d in content.displays) {
                if (d.displayID == displayId_) {
                    targetDisplay = d;
                    break;
                }
            }
            if (targetDisplay == nil) {
                if (error != nullptr) *error = "selected macOS display not found in SCShareableContent";
                return false;
            }

            SCContentFilter* filter = [[SCContentFilter alloc] initWithDisplay:targetDisplay
                                                              excludingWindows:@[]];
            SCStreamConfiguration* cfg = [[SCStreamConfiguration alloc] init];
            cfg.width = static_cast<size_t>(w);
            cfg.height = static_cast<size_t>(h);
            cfg.pixelFormat = kCVPixelFormatType_32BGRA;
            cfg.showsCursor = captureCursor_ ? YES : NO;
            cfg.queueDepth = 3;
            cfg.minimumFrameInterval = CMTimeMake(1, 120);
            cfg.colorSpaceName = kCGColorSpaceSRGB;

            output_ = [[VellumStreamOutput alloc]
                initWithCallback:[this](CVPixelBufferRef buf) { OnFrameArrived(buf); }
                   errorCallback:[this](const std::string& reason) {
                       {
                           std::lock_guard<std::mutex> lock(mutex_);
                           state_ = SourceState::kUnavailable;
                           stateReason_ = reason;
                       }
                       Wake();
                   }];

            stream_ = [[SCStream alloc] initWithFilter:filter configuration:cfg delegate:output_];
            queue_ = dispatch_queue_create("dev.uta.vellum.screencapture", DISPATCH_QUEUE_SERIAL);

            NSError* addErr = nil;
            if (![stream_ addStreamOutput:output_
                                     type:SCStreamOutputTypeScreen
                       sampleHandlerQueue:queue_
                                    error:&addErr]) {
                if (error != nullptr) {
                    const char* msg = addErr ? [[addErr localizedDescription] UTF8String] : "unknown";
                    *error = std::string("SCStream addStreamOutput failed: ") + (msg ? msg : "unknown");
                }
                [output_ invalidate];
                output_ = nil;
                stream_ = nil;
                queue_ = nil;
                return false;
            }

            dispatch_semaphore_t startSem = dispatch_semaphore_create(0);
            __block NSError* startErr = nil;
            [stream_ startCaptureWithCompletionHandler:^(NSError* e) {
                startErr = e;
                dispatch_semaphore_signal(startSem);
            }];
            if (dispatch_semaphore_wait(startSem, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC)) != 0 ||
                startErr != nil) {
                if (error != nullptr) {
                    const char* msg = startErr ? [[startErr localizedDescription] UTF8String] : "timeout";
                    *error = std::string("SCStream startCapture failed: ") + (msg ? msg : "unknown");
                }
                StopStream();
                return false;
            }
            ++deviceGeneration_;
            return true;
        }
    }

    void StopStream() {
        @autoreleasepool {
            if (output_ != nil) {
                [output_ invalidate];
            }
            if (stream_ != nil) {
                if (output_ != nil) {
                    [stream_ removeStreamOutput:output_ type:SCStreamOutputTypeScreen error:nil];
                }
                dispatch_semaphore_t sem = dispatch_semaphore_create(0);
                [stream_ stopCaptureWithCompletionHandler:^(NSError* /*e*/) {
                    dispatch_semaphore_signal(sem);
                }];
                dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
                stream_ = nil;
            }
            if (queue_ != nil) {
                dispatch_sync(queue_, ^{});
                queue_ = nil;
            }
            output_ = nil;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (pendingBuffer_ != nullptr) {
            CVPixelBufferRelease(pendingBuffer_);
            pendingBuffer_ = nullptr;
        }
        if (videoBuffer_ != nullptr) {
            CVPixelBufferRelease(videoBuffer_);
            videoBuffer_ = nullptr;
        }
    }

    void OnFrameArrived(CVPixelBufferRef buf) {
        CVPixelBufferRetain(buf);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (pendingBuffer_ != nullptr) {
                CVPixelBufferRelease(pendingBuffer_);
            }
            pendingBuffer_ = buf;
            pendingArrived_ = Clock::now();
            ++stats_.arrivedFrames;
        }
        cv_.notify_one();
    }

    CGDirectDisplayID displayId_ = 0;
    bool captureCursor_ = true;
    CaptureLimits limits_;

    SCStream* stream_ = nil;
    VellumStreamOutput* output_ = nil;
    dispatch_queue_t queue_ = nil;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    CVPixelBufferRef pendingBuffer_ = nullptr;
    Clock::time_point pendingArrived_{};
    bool woken_ = false;
    CaptureStats stats_;

    bool videoMode_ = false;
    bool needsCpuRefresh_ = false;
    CVPixelBufferRef videoBuffer_ = nullptr;
    uint64_t deviceGeneration_ = 1;
    std::vector<uint8_t> cpuFrame_;
    bool updated_ = false;
    bool hasTiming_ = false;
    FrameTiming lastTiming_{};
    SourceState state_ = SourceState::kReady;
    std::string stateReason_;
};

}  // namespace

bool ListMonitors(std::vector<MonitorInfo>* monitors, std::string* error) {
    monitors->clear();
    uint32_t count = 0;
    if (CGGetActiveDisplayList(0, nullptr, &count) != kCGErrorSuccess || count == 0) {
        if (error != nullptr) *error = "no active macOS displays found";
        return false;
    }
    std::vector<CGDirectDisplayID> ids(count);
    if (CGGetActiveDisplayList(count, ids.data(), &count) != kCGErrorSuccess || count == 0) {
        if (error != nullptr) *error = "CGGetActiveDisplayList failed";
        return false;
    }
    ids.resize(count);

    const CGDirectDisplayID mainId = CGMainDisplayID();
    std::stable_partition(ids.begin(), ids.end(),
                          [mainId](CGDirectDisplayID id) { return id == mainId; });

    for (size_t i = 0; i < ids.size(); ++i) {
        int w = 0;
        int h = 0;
        DisplayPixelDimensions(ids[i], &w, &h);
        MonitorInfo info;
        info.deviceName = "Display " + std::to_string(i + 1) + " (#" + std::to_string(ids[i]) + ")";
        info.key = DisplayUuidKey(ids[i]);
        info.width = w;
        info.height = h;
        info.primary = (ids[i] == mainId);
        monitors->push_back(std::move(info));
    }
    return true;
}

std::unique_ptr<FrameSource> OpenCaptureSource(int monitorIndex, bool captureCursor,
                                               bool /*useDirtyRegions*/,
                                               const CaptureLimits& limits, std::string* error) {
    uint32_t count = 0;
    if (CGGetActiveDisplayList(0, nullptr, &count) != kCGErrorSuccess || count == 0) {
        if (error != nullptr) *error = "no active macOS displays found";
        return nullptr;
    }
    std::vector<CGDirectDisplayID> ids(count);
    if (CGGetActiveDisplayList(count, ids.data(), &count) != kCGErrorSuccess || count == 0) {
        if (error != nullptr) *error = "CGGetActiveDisplayList failed";
        return nullptr;
    }
    ids.resize(count);
    const CGDirectDisplayID mainId = CGMainDisplayID();
    std::stable_partition(ids.begin(), ids.end(),
                          [mainId](CGDirectDisplayID id) { return id == mainId; });

    if (monitorIndex < 0 || static_cast<size_t>(monitorIndex) >= ids.size()) {
        if (error != nullptr) *error = "monitor index out of range";
        return nullptr;
    }

    const CGDirectDisplayID targetId = ids[static_cast<size_t>(monitorIndex)];
    auto src = std::make_unique<MacCaptureSource>(targetId, captureCursor, limits);
    if (!src->Start(error)) {
        return nullptr;
    }
    return src;
}

}  // namespace qvdp
