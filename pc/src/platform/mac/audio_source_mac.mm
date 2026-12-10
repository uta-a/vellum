#import <CoreAudio/CoreAudio.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreMedia/CoreMedia.h>
#import <Foundation/Foundation.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "audio_source.h"

// macOS 13+ ScreenCaptureKit によるシステム音声ループバック（48kHz ステレオ PCM16LE）。

namespace {

constexpr size_t kChunkFrames = 480;  // 10ms @ 48kHz

int16_t FloatToInt16(float sample) {
    if (!std::isfinite(sample)) return 0;
    return static_cast<int16_t>(std::lround(std::clamp(sample, -1.0f, 1.0f) * 32767.0f));
}

}  // namespace

@interface VellumAudioStreamOutput : NSObject <SCStreamOutput>
- (instancetype)initWithCallback:(qvdp::AudioSource::ChunkCallback)cb;
- (void)invalidate;
@end

@implementation VellumAudioStreamOutput {
    std::mutex _cbMutex;
    qvdp::AudioSource::ChunkCallback _cb;
    std::vector<int16_t> _accum;
}

- (instancetype)initWithCallback:(qvdp::AudioSource::ChunkCallback)cb {
    self = [super init];
    if (self) {
        _cb = std::move(cb);
        _accum.reserve(kChunkFrames * 4);
    }
    return self;
}

- (void)invalidate {
    std::lock_guard<std::mutex> lock(_cbMutex);
    _cb = nullptr;
}

- (void)stream:(SCStream*)stream
    didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
                   ofType:(SCStreamOutputType)type {
    (void)stream;
    if (type != SCStreamOutputTypeAudio || !CMSampleBufferIsValid(sampleBuffer)) {
        return;
    }

    std::lock_guard<std::mutex> lock(_cbMutex);
    if (!_cb) {
        return;
    }

    CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(sampleBuffer);
    const AudioStreamBasicDescription* asbd =
        fmt ? CMAudioFormatDescriptionGetStreamBasicDescription(fmt) : nullptr;
    if (asbd == nullptr || asbd->mChannelsPerFrame < 1 ||
        static_cast<uint32_t>(std::lround(asbd->mSampleRate)) != qvdp::kAudioSampleRate) {
        return;
    }

    const CMItemCount numFrames = CMSampleBufferGetNumSamples(sampleBuffer);
    if (numFrames <= 0) return;

    // 必要バイト数を先に問い合わせて 16 バイト境界で確保する（ステレオ non-interleaved は 2 バッファ）
    size_t ablSize = 0;
    if (CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(
            sampleBuffer, &ablSize, nullptr, 0, nullptr, nullptr, 0, nullptr) != noErr ||
        ablSize < sizeof(AudioBufferList)) {
        return;
    }
    std::vector<uint8_t> ablStorage(ablSize + 16, 0);
    uintptr_t rawPtr = reinterpret_cast<uintptr_t>(ablStorage.data());
    uintptr_t alignedPtr = (rawPtr + 15u) & ~static_cast<uintptr_t>(15u);
    auto* abl = reinterpret_cast<AudioBufferList*>(alignedPtr);

    CMBlockBufferRef block = nullptr;
    if (CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(
            sampleBuffer, nullptr, abl, ablSize, nullptr, nullptr,
            kCMSampleBufferFlag_AudioBufferList_Assure16ByteAlignment, &block) != noErr) {
        if (block != nullptr) CFRelease(block);
        return;
    }

    const bool isFloat = (asbd->mFormatFlags & kAudioFormatFlagIsFloat) != 0 &&
                         asbd->mBitsPerChannel == 32;
    const bool isPcm16 = (asbd->mFormatFlags & kAudioFormatFlagIsSignedInteger) != 0 &&
                         asbd->mBitsPerChannel == 16;
    const bool isNonInterleaved = (asbd->mFormatFlags & kAudioFormatFlagIsNonInterleaved) != 0;

    if (isFloat && !isNonInterleaved && abl->mNumberBuffers >= 1 &&
        abl->mBuffers[0].mData != nullptr) {
        const uint32_t ch = asbd->mChannelsPerFrame;
        const size_t maxFrames = abl->mBuffers[0].mDataByteSize / (sizeof(float) * ch);
        const size_t safeFrames = std::min(static_cast<size_t>(numFrames), maxFrames);
        const float* src = static_cast<const float*>(abl->mBuffers[0].mData);
        for (size_t i = 0; i < safeFrames; ++i) {
            const float l = src[i * ch];
            const float r = ch >= 2 ? src[i * ch + 1] : l;
            _accum.push_back(FloatToInt16(l));
            _accum.push_back(FloatToInt16(r));
        }
    } else if (isFloat && isNonInterleaved && abl->mNumberBuffers >= 1 &&
               abl->mBuffers[0].mData != nullptr) {
        const float* left = static_cast<const float*>(abl->mBuffers[0].mData);
        const size_t leftFrames = abl->mBuffers[0].mDataByteSize / sizeof(float);
        const bool hasRight = (abl->mNumberBuffers >= 2 && abl->mBuffers[1].mData != nullptr);
        const float* right = hasRight ? static_cast<const float*>(abl->mBuffers[1].mData) : left;
        const size_t rightFrames =
            hasRight ? (abl->mBuffers[1].mDataByteSize / sizeof(float)) : leftFrames;
        const size_t safeFrames =
            std::min(static_cast<size_t>(numFrames), std::min(leftFrames, rightFrames));
        for (size_t i = 0; i < safeFrames; ++i) {
            _accum.push_back(FloatToInt16(left[i]));
            _accum.push_back(FloatToInt16(right[i]));
        }
    } else if (isPcm16 && !isNonInterleaved && abl->mNumberBuffers >= 1 &&
               abl->mBuffers[0].mData != nullptr) {
        const uint32_t ch = asbd->mChannelsPerFrame;
        const size_t maxFrames = abl->mBuffers[0].mDataByteSize / (sizeof(int16_t) * ch);
        const size_t safeFrames = std::min(static_cast<size_t>(numFrames), maxFrames);
        const int16_t* src = static_cast<const int16_t*>(abl->mBuffers[0].mData);
        for (size_t i = 0; i < safeFrames; ++i) {
            const int16_t l = src[i * ch];
            const int16_t r = ch >= 2 ? src[i * ch + 1] : l;
            _accum.push_back(l);
            _accum.push_back(r);
        }
    }

    if (block != nullptr) {
        CFRelease(block);
    }

    constexpr size_t kChunkSamples = kChunkFrames * qvdp::kAudioChannels;
    while (_accum.size() >= kChunkSamples) {
        _cb(qvdp::kAudioSampleRate, qvdp::kAudioChannels,
            reinterpret_cast<const uint8_t*>(_accum.data()), kChunkSamples * sizeof(int16_t));
        _accum.erase(_accum.begin(), _accum.begin() + static_cast<ptrdiff_t>(kChunkSamples));
    }
}

@end

namespace qvdp {
namespace {

class MacAudioLoopbackSource final : public AudioSource {
public:
    explicit MacAudioLoopbackSource(ChunkCallback cb) : callback_(std::move(cb)) {}
    ~MacAudioLoopbackSource() override { Stop(); }

    bool Start(std::string* error) {
        if (!CGPreflightScreenCaptureAccess()) {
            if (error != nullptr) *error = "Screen Recording permission required for macOS audio capture";
            return false;
        }
        @autoreleasepool {
            dispatch_semaphore_t sem = dispatch_semaphore_create(0);
            __block SCShareableContent* content = nil;
            [SCShareableContent getShareableContentExcludingDesktopWindows:NO
                                                       onScreenWindowsOnly:YES
                                                         completionHandler:^(SCShareableContent* c, NSError* /*e*/) {
                                                             content = c;
                                                             dispatch_semaphore_signal(sem);
                                                         }];
            if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC)) != 0 ||
                content == nil || content.displays.count == 0) {
                if (error != nullptr) *error = "no macOS display available for ScreenCaptureKit audio";
                return false;
            }

            SCContentFilter* filter =
                [[SCContentFilter alloc] initWithDisplay:content.displays[0] excludingWindows:@[]];
            SCStreamConfiguration* cfg = [[SCStreamConfiguration alloc] init];
            cfg.width = 2;
            cfg.height = 2;
            cfg.minimumFrameInterval = CMTimeMake(1, 1);
            cfg.capturesAudio = YES;
            cfg.sampleRate = static_cast<NSInteger>(kAudioSampleRate);
            cfg.channelCount = static_cast<NSInteger>(kAudioChannels);

            output_ = [[VellumAudioStreamOutput alloc] initWithCallback:callback_];
            stream_ = [[SCStream alloc] initWithFilter:filter configuration:cfg delegate:nil];
            queue_ = dispatch_queue_create("dev.uta.vellum.audiocapture", DISPATCH_QUEUE_SERIAL);

            NSError* addErr = nil;
            if (![stream_ addStreamOutput:output_
                                     type:SCStreamOutputTypeAudio
                       sampleHandlerQueue:queue_
                                    error:&addErr]) {
                if (error != nullptr) *error = "SCStream addStreamOutput(Audio) failed";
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
                if (error != nullptr) *error = "SCStream audio startCapture failed";
                Stop();
                return false;
            }
            return true;
        }
    }

    void Stop() override {
        @autoreleasepool {
            if (output_ != nil) {
                [output_ invalidate];
            }
            if (stream_ != nil) {
                if (output_ != nil) {
                    [stream_ removeStreamOutput:output_ type:SCStreamOutputTypeAudio error:nil];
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
    }

private:
    ChunkCallback callback_;
    SCStream* stream_ = nil;
    VellumAudioStreamOutput* output_ = nil;
    dispatch_queue_t queue_ = nil;
};

}  // namespace

std::unique_ptr<AudioSource> OpenAudioLoopback(AudioSource::ChunkCallback callback,
                                               std::string* error) {
    auto src = std::make_unique<MacAudioLoopbackSource>(std::move(callback));
    if (!src->Start(error)) {
        return nullptr;
    }
    return src;
}

}  // namespace qvdp
