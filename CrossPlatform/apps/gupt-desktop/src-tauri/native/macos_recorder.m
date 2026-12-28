#import "macos_recorder.h"

#import <AppKit/AppKit.h>
#import <AVFoundation/AVFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint32_t kGuptSampleRate = 48000;
static const uint32_t kGuptChannels = 2;
static const size_t kRingCapacitySamples = 48000 * 2 * 2; // ~2 seconds stereo

typedef struct {
    pthread_mutex_t lock;
    int16_t* data;
    size_t capacity;
    size_t read_pos;
    size_t write_pos;
    size_t count;
} GuptPcmRing;

static void ring_init(GuptPcmRing* r, size_t cap) {
    pthread_mutex_init(&r->lock, NULL);
    r->data = (int16_t*)calloc(cap, sizeof(int16_t));
    r->capacity = cap;
    r->read_pos = 0;
    r->write_pos = 0;
    r->count = 0;
}

static void ring_clear(GuptPcmRing* r) {
    pthread_mutex_lock(&r->lock);
    r->read_pos = 0;
    r->write_pos = 0;
    r->count = 0;
    pthread_mutex_unlock(&r->lock);
}

static void ring_push(GuptPcmRing* r, const int16_t* samples, size_t sample_count) {
    if (!r->data || sample_count == 0) return;
    pthread_mutex_lock(&r->lock);
    for (size_t i = 0; i < sample_count; ++i) {
        if (r->count == r->capacity) {
            r->read_pos = (r->read_pos + 1) % r->capacity;
            r->count--;
        }
        r->data[r->write_pos] = samples[i];
        r->write_pos = (r->write_pos + 1) % r->capacity;
        r->count++;
    }
    pthread_mutex_unlock(&r->lock);
}

static size_t ring_pop(GuptPcmRing* r, int16_t* out, size_t max_samples) {
    if (!r->data || max_samples == 0) return 0;
    pthread_mutex_lock(&r->lock);
    size_t n = (r->count < max_samples) ? r->count : max_samples;
    for (size_t i = 0; i < n; ++i) {
        out[i] = r->data[r->read_pos];
        r->read_pos = (r->read_pos + 1) % r->capacity;
    }
    r->count -= n;
    pthread_mutex_unlock(&r->lock);
    return n;
}

static int16_t clamp_i16(int32_t v) {
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
}

// ── Microphone permissions ───────────────────────────────────────────────────

int gupt_mic_permission_status(void) {
    @autoreleasepool {
        AVAuthorizationStatus st = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio];
        switch (st) {
            case AVAuthorizationStatusNotDetermined: return 0;
            case AVAuthorizationStatusRestricted: return 1;
            case AVAuthorizationStatusDenied: return 2;
            case AVAuthorizationStatusAuthorized: return 3;
        }
        return 0;
    }
}

void gupt_mic_permission_request(void) {
    @autoreleasepool {
        [AVCaptureDevice requestAccessForMediaType:AVMediaTypeAudio completionHandler:^(BOOL granted) {
            (void)granted;
        }];
    }
}

// ── Shared ScreenCaptureKit audio delegate (macOS 13+) ───────────────────────

API_AVAILABLE(macos(13.0))
@interface GuptScAudioOutput : NSObject <SCStreamOutput, SCStreamDelegate>
@property (nonatomic, assign) GuptPcmRing* targetRing;
@end

API_AVAILABLE(macos(13.0))
@implementation GuptScAudioOutput

- (void)stream:(SCStream*)stream
    didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
    ofType:(SCStreamOutputType)type {
    (void)stream;
    if (type != SCStreamOutputTypeAudio || !self.targetRing || !CMSampleBufferDataIsReady(sampleBuffer)) {
        return;
    }

    CMAudioFormatDescriptionRef fmtDesc = CMSampleBufferGetFormatDescription(sampleBuffer);
    const AudioStreamBasicDescription* asbd = fmtDesc ? CMAudioFormatDescriptionGetStreamBasicDescription(fmtDesc) : NULL;
    if (!asbd || asbd->mChannelsPerFrame == 0) return;

    CMItemCount frames = CMSampleBufferGetNumSamples(sampleBuffer);
    if (frames <= 0) return;

    size_t audioBufListSize = 0;
    CMBlockBufferRef blockBuf = NULL;
    OSStatus szStatus = CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(
        sampleBuffer,
        &audioBufListSize,
        NULL,
        0,
        NULL,
        NULL,
        kCMSampleBufferFlag_AudioBufferList_Assure16ByteAlignment,
        NULL
    );
    if (szStatus != noErr || audioBufListSize == 0) return;

    AudioBufferList* abl = (AudioBufferList*)malloc(audioBufListSize);
    if (!abl) return;

    OSStatus status = CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(
        sampleBuffer,
        NULL,
        abl,
        audioBufListSize,
        NULL,
        NULL,
        kCMSampleBufferFlag_AudioBufferList_Assure16ByteAlignment,
        &blockBuf
    );
    if (status == noErr && abl->mNumberBuffers > 0) {
        BOOL isFloat = (asbd->mFormatFlags & kAudioFormatFlagIsFloat) != 0;
        BOOL isNonInterleaved = (asbd->mFormatFlags & kAudioFormatFlagIsNonInterleaved) != 0;
        UInt32 ch = asbd->mChannelsPerFrame;

        int16_t* stereo = (int16_t*)malloc((size_t)frames * 2 * sizeof(int16_t));
        if (stereo) {
            if (isFloat) {
                if (isNonInterleaved && abl->mNumberBuffers >= 1) {
                    const float* left = (const float*)abl->mBuffers[0].mData;
                    const float* right = (abl->mNumberBuffers >= 2) ? (const float*)abl->mBuffers[1].mData : left;
                    if (left && right) {
                        for (CMItemCount i = 0; i < frames; ++i) {
                            stereo[i * 2] = clamp_i16((int32_t)lrintf(left[i] * 32767.0f));
                            stereo[i * 2 + 1] = clamp_i16((int32_t)lrintf(right[i] * 32767.0f));
                        }
                        ring_push(self.targetRing, stereo, (size_t)frames * 2);
                    }
                } else if (abl->mBuffers[0].mData) {
                    const float* interleaved = (const float*)abl->mBuffers[0].mData;
                    for (CMItemCount i = 0; i < frames; ++i) {
                        float l = interleaved[i * ch];
                        float r = (ch >= 2) ? interleaved[i * ch + 1] : l;
                        stereo[i * 2] = clamp_i16((int32_t)lrintf(l * 32767.0f));
                        stereo[i * 2 + 1] = clamp_i16((int32_t)lrintf(r * 32767.0f));
                    }
                    ring_push(self.targetRing, stereo, (size_t)frames * 2);
                }
            } else if ((asbd->mFormatFlags & kAudioFormatFlagIsSignedInteger) != 0 && asbd->mBitsPerChannel == 16) {
                if (isNonInterleaved && abl->mNumberBuffers >= 1) {
                    const int16_t* left = (const int16_t*)abl->mBuffers[0].mData;
                    const int16_t* right = (abl->mNumberBuffers >= 2) ? (const int16_t*)abl->mBuffers[1].mData : left;
                    if (left && right) {
                        for (CMItemCount i = 0; i < frames; ++i) {
                            stereo[i * 2] = left[i];
                            stereo[i * 2 + 1] = right[i];
                        }
                        ring_push(self.targetRing, stereo, (size_t)frames * 2);
                    }
                } else if (abl->mBuffers[0].mData) {
                    const int16_t* interleaved = (const int16_t*)abl->mBuffers[0].mData;
                    for (CMItemCount i = 0; i < frames; ++i) {
                        int16_t l = interleaved[i * ch];
                        int16_t r = (ch >= 2) ? interleaved[i * ch + 1] : l;
                        stereo[i * 2] = l;
                        stereo[i * 2 + 1] = r;
                    }
                    ring_push(self.targetRing, stereo, (size_t)frames * 2);
                }
            }
            free(stereo);
        }
    }
    if (blockBuf) CFRelease(blockBuf);
    free(abl);
}

- (void)stream:(SCStream*)stream didStopWithError:(NSError*)error {
    (void)stream;
    (void)error;
}

@end

// Helper: start an AVAudioEngine mic tap feeding a stereo 48kHz int16 ring buffer.
static AVAudioEngine* start_mic_capture_to_ring(GuptPcmRing* ring, NSMutableString* notes) {
    AVAuthorizationStatus st = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio];
    if (st == AVAuthorizationStatusDenied || st == AVAuthorizationStatusRestricted) {
        [notes appendString:@"Microphone permission denied. "];
        return nil;
    }

    AVAudioEngine* engine = [[AVAudioEngine alloc] init];
    AVAudioInputNode* input = engine.inputNode;
    AVAudioFormat* srcFmt = [input outputFormatForBus:0];
    if (!srcFmt || srcFmt.sampleRate <= 0 || srcFmt.channelCount == 0) {
        [notes appendString:@"No microphone input device available. "];
        return nil;
    }

    AVAudioFormat* dstFmt = [[AVAudioFormat alloc]
        initWithCommonFormat:AVAudioPCMFormatInt16
                  sampleRate:kGuptSampleRate
                    channels:kGuptChannels
                 interleaved:YES];
    AVAudioConverter* converter = [[AVAudioConverter alloc] initFromFormat:srcFmt toFormat:dstFmt];
    if (!converter) {
        [notes appendString:@"Microphone format converter unavailable. "];
        return nil;
    }

    [input installTapOnBus:0
                bufferSize:1024
                    format:srcFmt
                     block:^(AVAudioPCMBuffer* buffer, AVAudioTime* when) {
                         (void)when;
                         if (!buffer || buffer.frameLength == 0) return;
                         double ratio = (double)kGuptSampleRate / srcFmt.sampleRate;
                         AVAudioFrameCount outCap = (AVAudioFrameCount)ceil((double)buffer.frameLength * ratio) + 64;
                         AVAudioPCMBuffer* converted = [[AVAudioPCMBuffer alloc]
                             initWithPCMFormat:dstFmt
                                 frameCapacity:outCap];
                         __block BOOL consumed = NO;
                         NSError* convErr = nil;
                         AVAudioConverterOutputStatus res = [converter
                             convertToBuffer:converted
                                       error:&convErr
                             withInputFromBlock:^AVAudioBuffer*(AVAudioPacketCount inNumPackets, AVAudioConverterInputStatus* outStatus) {
                                 (void)inNumPackets;
                                 if (consumed) {
                                     *outStatus = AVAudioConverterInputStatus_NoDataNow;
                                     return nil;
                                 }
                                 consumed = YES;
                                 *outStatus = AVAudioConverterInputStatus_HaveData;
                                 return buffer;
                             }];
                         if ((res == AVAudioConverterOutputStatus_HaveData ||
                              res == AVAudioConverterOutputStatus_InputRanDry) &&
                             converted.frameLength > 0 &&
                             converted.int16ChannelData != NULL) {
                             const int16_t* pcm = converted.int16ChannelData[0];
                             ring_push(ring, pcm, (size_t)converted.frameLength * kGuptChannels);
                         }
                     }];

    NSError* startErr = nil;
    if (![engine startAndReturnError:&startErr]) {
        [input removeTapOnBus:0];
        [notes appendFormat:@"Microphone start failed: %@. ", startErr.localizedDescription ?: @"unknown"];
        return nil;
    }
    return engine;
}

// Helper: start ScreenCaptureKit system audio capture (macOS 13.0+) feeding a ring buffer.
static id start_system_audio_capture_to_ring(GuptPcmRing* ring, id* outDelegate, NSMutableString* notes) {
    if (@available(macOS 13.0, *)) {
        if (!CGPreflightScreenCaptureAccess()) {
            [notes appendString:@"System audio requires Screen Recording permission. "];
            return nil;
        }
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        __block SCShareableContent* content = nil;
        __block NSError* scErr = nil;
        [SCShareableContent getShareableContentWithCompletionHandler:^(SCShareableContent* sc, NSError* err) {
            content = sc;
            scErr = err;
            dispatch_semaphore_signal(sem);
        }];
        long waitRes = dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2.5 * NSEC_PER_SEC)));
        if (waitRes != 0 || !content || content.displays.count == 0) {
            [notes appendFormat:@"System audio unavailable: %@. ", scErr.localizedDescription ?: @"timeout"];
            return nil;
        }

        SCDisplay* display = content.displays.firstObject;
        SCContentFilter* filter = [[SCContentFilter alloc] initWithDisplay:display excludingWindows:@[]];
        SCStreamConfiguration* cfg = [[SCStreamConfiguration alloc] init];
        cfg.width = 2;
        cfg.height = 2;
        cfg.minimumFrameInterval = CMTimeMake(1, 1);
        cfg.capturesAudio = YES;
        cfg.sampleRate = kGuptSampleRate;
        cfg.channelCount = kGuptChannels;
        if ([cfg respondsToSelector:@selector(setExcludesCurrentProcessAudio:)]) {
            cfg.excludesCurrentProcessAudio = YES;
        }

        GuptScAudioOutput* delegate = [[GuptScAudioOutput alloc] init];
        delegate.targetRing = ring;

        SCStream* stream = [[SCStream alloc] initWithFilter:filter configuration:cfg delegate:delegate];
        dispatch_queue_t q = dispatch_queue_create("com.gupt.sc_audio", DISPATCH_QUEUE_SERIAL);
        NSError* addErr = nil;
        if (![stream addStreamOutput:delegate type:SCStreamOutputTypeAudio sampleHandlerQueue:q error:&addErr]) {
            [notes appendFormat:@"System audio stream setup failed: %@. ", addErr.localizedDescription ?: @"unknown"];
            return nil;
        }

        __block BOOL started = NO;
        __block NSError* startErr = nil;
        dispatch_semaphore_t startSem = dispatch_semaphore_create(0);
        [stream startCaptureWithCompletionHandler:^(NSError* err) {
            started = (err == nil);
            startErr = err;
            dispatch_semaphore_signal(startSem);
        }];
        dispatch_semaphore_wait(startSem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2.5 * NSEC_PER_SEC)));
        if (!started) {
            [notes appendFormat:@"System audio start failed: %@. ", startErr.localizedDescription ?: @"timeout"];
            return nil;
        }

        if (outDelegate) *outDelegate = delegate;
        return stream;
    } else {
        [notes appendString:@"System audio capture requires macOS 13 or later. "];
        return nil;
    }
}

static void stop_sc_stream(id streamObj) {
    if (!streamObj) return;
    if (@available(macOS 13.0, *)) {
        SCStream* stream = (SCStream*)streamObj;
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        [stream stopCaptureWithCompletionHandler:^(NSError* err) {
            (void)err;
            dispatch_semaphore_signal(sem);
        }];
        dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1.5 * NSEC_PER_SEC)));
    }
}

// ── Recorder State ───────────────────────────────────────────────────────────

static pthread_mutex_t g_rec_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_rec_once_init = false;
static GuptPcmRing g_rec_mic_ring;
static GuptPcmRing g_rec_sys_ring;
static AVAssetWriter* g_writer = nil;
static AVAssetWriterInput* g_video_input = nil;
static AVAssetWriterInputPixelBufferAdaptor* g_pixel_adaptor = nil;
static AVAssetWriterInput* g_audio_input = nil;
static AVAudioEngine* g_rec_mic_engine = nil;
static id g_rec_sc_stream = nil;
static id g_rec_sc_delegate = nil;
static CMAudioFormatDescriptionRef g_pcm_fmt_desc = NULL;
static bool g_rec_active = false;
static bool g_rec_has_audio = false;
static bool g_rec_mic_on = false;
static bool g_rec_sys_on = false;
static uint32_t g_rec_width = 0;
static uint32_t g_rec_height = 0;
static uint32_t g_rec_fps = 15;
static uint64_t g_rec_video_frames = 0;
static uint64_t g_rec_audio_frames = 0;
static uint64_t g_rec_start_ns = 0;
static int64_t g_rec_last_pts_us = -1;
static NSString* g_rec_path = nil;
static char g_rec_error[512] = {0};
static char g_rec_notes[512] = {0};

static void ensure_rec_rings(void) {
    if (!g_rec_once_init) {
        ring_init(&g_rec_mic_ring, kRingCapacitySamples);
        ring_init(&g_rec_sys_ring, kRingCapacitySamples);
        g_rec_once_init = true;
    }
}

static uint64_t now_monotonic_ns(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static void set_cstr(char* dst, size_t cap, NSString* msg) {
    const char* s = msg ? msg.UTF8String : "";
    snprintf(dst, cap, "%s", s ? s : "");
}

bool gupt_rec_start(const char* mp4_path, uint32_t width, uint32_t height, uint32_t fps, int audio_mode) {
    @autoreleasepool {
        pthread_mutex_lock(&g_rec_lock);
        if (g_rec_active) {
            pthread_mutex_unlock(&g_rec_lock);
            return false;
        }
        ensure_rec_rings();
        ring_clear(&g_rec_mic_ring);
        ring_clear(&g_rec_sys_ring);
        g_rec_error[0] = '\0';
        g_rec_notes[0] = '\0';

        uint32_t w = width & ~1u;
        uint32_t h = height & ~1u;
        if (!mp4_path || w < 16 || h < 16) {
            snprintf(g_rec_error, sizeof(g_rec_error), "Invalid recording path or dimensions (%ux%u)", width, height);
            pthread_mutex_unlock(&g_rec_lock);
            return false;
        }
        if (fps < 5 || fps > 60) fps = 15;

        NSString* pathStr = [NSString stringWithUTF8String:mp4_path];
        NSURL* outUrl = [NSURL fileURLWithPath:pathStr];
        [[NSFileManager defaultManager] removeItemAtURL:outUrl error:nil];

        NSError* err = nil;
        AVAssetWriter* writer = [[AVAssetWriter alloc] initWithURL:outUrl fileType:AVFileTypeMPEG4 error:&err];
        if (!writer || err) {
            set_cstr(g_rec_error, sizeof(g_rec_error), err.localizedDescription ?: @"Failed to create AVAssetWriter");
            pthread_mutex_unlock(&g_rec_lock);
            return false;
        }

        NSDictionary* videoCompression = @{
            AVVideoAverageBitRateKey: @(w * h >= 1920 * 1080 ? 4000000 : 2500000),
            AVVideoMaxKeyFrameIntervalKey: @(fps * 2),
            AVVideoExpectedSourceFrameRateKey: @(fps),
        };
        NSDictionary* videoSettings = @{
            AVVideoCodecKey: AVVideoCodecTypeH264,
            AVVideoWidthKey: @(w),
            AVVideoHeightKey: @(h),
            AVVideoCompressionPropertiesKey: videoCompression,
        };
        AVAssetWriterInput* videoInput = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:videoSettings];
        videoInput.expectsMediaDataInRealTime = YES;

        NSDictionary* pixAttrs = @{
            (NSString*)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA),
            (NSString*)kCVPixelBufferWidthKey: @(w),
            (NSString*)kCVPixelBufferHeightKey: @(h),
        };
        AVAssetWriterInputPixelBufferAdaptor* adaptor =
            [AVAssetWriterInputPixelBufferAdaptor assetWriterInputPixelBufferAdaptorWithAssetWriterInput:videoInput
                                                                           sourcePixelBufferAttributes:pixAttrs];
        if (![writer canAddInput:videoInput]) {
            set_cstr(g_rec_error, sizeof(g_rec_error), @"Cannot add H.264 video input to AVAssetWriter");
            pthread_mutex_unlock(&g_rec_lock);
            return false;
        }
        [writer addInput:videoInput];

        // Start requested audio sources (matching Windows bitmask: bit 0 = mic, bit 1 = system)
        NSMutableString* notes = [NSMutableString string];
        bool wantMic = (audio_mode & 1) != 0;
        bool wantSys = (audio_mode & 2) != 0;
        AVAudioEngine* micEngine = nil;
        id scStream = nil;
        id scDelegate = nil;

        if (wantMic) {
            micEngine = start_mic_capture_to_ring(&g_rec_mic_ring, notes);
        }
        if (wantSys) {
            scStream = start_system_audio_capture_to_ring(&g_rec_sys_ring, &scDelegate, notes);
        }

        bool hasAudio = (micEngine != nil || scStream != nil);
        AVAssetWriterInput* audioInput = nil;
        CMAudioFormatDescriptionRef pcmFmt = NULL;
        if (hasAudio) {
            NSDictionary* audioSettings = @{
                AVFormatIDKey: @(kAudioFormatMPEG4AAC),
                AVSampleRateKey: @(kGuptSampleRate),
                AVNumberOfChannelsKey: @(kGuptChannels),
                AVEncoderBitRateKey: @(128000),
            };
            audioInput = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeAudio outputSettings:audioSettings];
            audioInput.expectsMediaDataInRealTime = YES;
            if ([writer canAddInput:audioInput]) {
                [writer addInput:audioInput];
                AudioStreamBasicDescription asbd = {0};
                asbd.mSampleRate = kGuptSampleRate;
                asbd.mFormatID = kAudioFormatLinearPCM;
                asbd.mFormatFlags = kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked;
                asbd.mBytesPerPacket = kGuptChannels * sizeof(int16_t);
                asbd.mFramesPerPacket = 1;
                asbd.mBytesPerFrame = kGuptChannels * sizeof(int16_t);
                asbd.mChannelsPerFrame = kGuptChannels;
                asbd.mBitsPerChannel = 16;
                CMAudioFormatDescriptionCreate(kCFAllocatorDefault, &asbd, 0, NULL, 0, NULL, NULL, &pcmFmt);
            } else {
                hasAudio = false;
                audioInput = nil;
                [notes appendString:@"AAC audio input rejected by AVAssetWriter. "];
            }
        }
        set_cstr(g_rec_notes, sizeof(g_rec_notes), notes);

        if (![writer startWriting]) {
            if (micEngine) { [micEngine.inputNode removeTapOnBus:0]; [micEngine stop]; }
            if (scStream) stop_sc_stream(scStream);
            if (pcmFmt) CFRelease(pcmFmt);
            set_cstr(g_rec_error, sizeof(g_rec_error), writer.error.localizedDescription ?: @"AVAssetWriter failed to start");
            pthread_mutex_unlock(&g_rec_lock);
            return false;
        }
        [writer startSessionAtSourceTime:kCMTimeZero];

        g_writer = writer;
        g_video_input = videoInput;
        g_pixel_adaptor = adaptor;
        g_audio_input = audioInput;
        g_rec_mic_engine = micEngine;
        g_rec_sc_stream = scStream;
        g_rec_sc_delegate = scDelegate;
        g_pcm_fmt_desc = pcmFmt;
        g_rec_mic_on = (micEngine != nil);
        g_rec_sys_on = (scStream != nil);
        g_rec_has_audio = hasAudio;
        g_rec_width = w;
        g_rec_height = h;
        g_rec_fps = fps;
        g_rec_video_frames = 0;
        g_rec_audio_frames = 0;
        g_rec_start_ns = now_monotonic_ns();
        g_rec_last_pts_us = -1;
        g_rec_path = pathStr;
        g_rec_active = true;

        pthread_mutex_unlock(&g_rec_lock);
        return true;
    }
}

bool gupt_rec_write_bgra(const uint8_t* bgra, uint32_t width, uint32_t height) {
    @autoreleasepool {
        pthread_mutex_lock(&g_rec_lock);
        if (!g_rec_active || !g_video_input || !g_pixel_adaptor || !bgra || width < g_rec_width || height < g_rec_height) {
            pthread_mutex_unlock(&g_rec_lock);
            return false;
        }
        if (!g_video_input.isReadyForMoreMediaData) {
            pthread_mutex_unlock(&g_rec_lock);
            return true;
        }

        CVPixelBufferRef pb = NULL;
        CVReturn poolRes = CVPixelBufferPoolCreatePixelBuffer(NULL, g_pixel_adaptor.pixelBufferPool, &pb);
        if (poolRes != kCVReturnSuccess || !pb) {
            CVReturn createRes = CVPixelBufferCreate(
                kCFAllocatorDefault,
                g_rec_width,
                g_rec_height,
                kCVPixelFormatType_32BGRA,
                NULL,
                &pb
            );
            if (createRes != kCVReturnSuccess || !pb) {
                pthread_mutex_unlock(&g_rec_lock);
                return false;
            }
        }

        CVPixelBufferLockBaseAddress(pb, 0);
        uint8_t* dst = (uint8_t*)CVPixelBufferGetBaseAddress(pb);
        size_t dstStride = CVPixelBufferGetBytesPerRow(pb);
        size_t copyBytes = (size_t)g_rec_width * 4;
        size_t srcStride = (size_t)width * 4;
        for (uint32_t y = 0; y < g_rec_height; ++y) {
            memcpy(dst + y * dstStride, bgra + y * srcStride, copyBytes);
        }
        CVPixelBufferUnlockBaseAddress(pb, 0);

        uint64_t elapsed_us = (now_monotonic_ns() - g_rec_start_ns) / 1000ULL;
        int64_t pts_us = (int64_t)elapsed_us;
        if (pts_us <= g_rec_last_pts_us) pts_us = g_rec_last_pts_us + 1;
        g_rec_last_pts_us = pts_us;
        CMTime pts = CMTimeMake(pts_us, 1000000);

        BOOL ok = [g_pixel_adaptor appendPixelBuffer:pb withPresentationTime:pts];
        CVPixelBufferRelease(pb);
        if (ok) {
            g_rec_video_frames++;
        } else if (g_writer && g_writer.error) {
            set_cstr(g_rec_error, sizeof(g_rec_error), g_writer.error.localizedDescription);
        }
        pthread_mutex_unlock(&g_rec_lock);
        return ok == YES;
    }
}

bool gupt_rec_write_audio_pump(uint32_t frames) {
    @autoreleasepool {
        pthread_mutex_lock(&g_rec_lock);
        if (!g_rec_active || !g_rec_has_audio || !g_audio_input || !g_pcm_fmt_desc || frames == 0) {
            pthread_mutex_unlock(&g_rec_lock);
            return false;
        }
        if (!g_audio_input.isReadyForMoreMediaData) {
            pthread_mutex_unlock(&g_rec_lock);
            return true;
        }

        size_t samples = (size_t)frames * kGuptChannels;
        size_t byteLen = samples * sizeof(int16_t);
        int16_t* mix = (int16_t*)calloc(samples, sizeof(int16_t));
        int16_t* tmp = (int16_t*)calloc(samples, sizeof(int16_t));
        if (!mix || !tmp) {
            free(mix);
            free(tmp);
            pthread_mutex_unlock(&g_rec_lock);
            return false;
        }

        if (g_rec_mic_on) {
            size_t got = ring_pop(&g_rec_mic_ring, tmp, samples);
            for (size_t i = 0; i < got; ++i) mix[i] = clamp_i16((int32_t)mix[i] + (int32_t)tmp[i]);
        }
        if (g_rec_sys_on) {
            size_t got = ring_pop(&g_rec_sys_ring, tmp, samples);
            for (size_t i = 0; i < got; ++i) mix[i] = clamp_i16((int32_t)mix[i] + (int32_t)tmp[i]);
        }
        free(tmp);

        CMBlockBufferRef block = NULL;
        OSStatus br = CMBlockBufferCreateWithMemoryBlock(
            kCFAllocatorDefault,
            NULL,
            byteLen,
            kCFAllocatorDefault,
            NULL,
            0,
            byteLen,
            0,
            &block
        );
        if (br != kCMBlockBufferNoErr || !block) {
            free(mix);
            pthread_mutex_unlock(&g_rec_lock);
            return false;
        }
        CMBlockBufferReplaceDataBytes(mix, block, 0, byteLen);
        free(mix);

        CMSampleTimingInfo timing = {0};
        timing.duration = CMTimeMake(1, kGuptSampleRate);
        timing.presentationTimeStamp = CMTimeMake((int64_t)g_rec_audio_frames, kGuptSampleRate);
        timing.decodeTimeStamp = kCMTimeInvalid;

        CMSampleBufferRef sample = NULL;
        size_t sampleSize = kGuptChannels * sizeof(int16_t);
        OSStatus sr = CMSampleBufferCreateReady(
            kCFAllocatorDefault,
            block,
            g_pcm_fmt_desc,
            (CMItemCount)frames,
            1,
            &timing,
            1,
            &sampleSize,
            &sample
        );
        CFRelease(block);

        BOOL ok = NO;
        if (sr == noErr && sample) {
            ok = [g_audio_input appendSampleBuffer:sample];
            CFRelease(sample);
            if (ok) g_rec_audio_frames += frames;
        }
        pthread_mutex_unlock(&g_rec_lock);
        return ok == YES;
    }
}

bool gupt_rec_stop(void) {
    @autoreleasepool {
        pthread_mutex_lock(&g_rec_lock);
        if (!g_rec_active) {
            pthread_mutex_unlock(&g_rec_lock);
            return false;
        }
        g_rec_active = false;
        AVAssetWriter* writer = g_writer;
        AVAssetWriterInput* videoInput = g_video_input;
        AVAssetWriterInput* audioInput = g_audio_input;
        AVAudioEngine* micEngine = g_rec_mic_engine;
        id scStream = g_rec_sc_stream;
        CMAudioFormatDescriptionRef pcmFmt = g_pcm_fmt_desc;
        uint64_t videoFrames = g_rec_video_frames;
        NSString* path = g_rec_path;

        g_writer = nil;
        g_video_input = nil;
        g_pixel_adaptor = nil;
        g_audio_input = nil;
        g_rec_mic_engine = nil;
        g_rec_sc_stream = nil;
        g_rec_sc_delegate = nil;
        g_pcm_fmt_desc = NULL;
        g_rec_has_audio = false;
        g_rec_mic_on = false;
        g_rec_sys_on = false;
        g_rec_path = nil;
        pthread_mutex_unlock(&g_rec_lock);

        if (micEngine) {
            [micEngine.inputNode removeTapOnBus:0];
            [micEngine stop];
        }
        if (scStream) {
            stop_sc_stream(scStream);
        }
        if (pcmFmt) {
            CFRelease(pcmFmt);
        }

        if (videoFrames == 0) {
            if (writer) [writer cancelWriting];
            if (path) [[NSFileManager defaultManager] removeItemAtPath:path error:nil];
            return false;
        }

        if (videoInput) [videoInput markAsFinished];
        if (audioInput) [audioInput markAsFinished];

        if (writer) {
            dispatch_semaphore_t sem = dispatch_semaphore_create(0);
            [writer finishWritingWithCompletionHandler:^{
                dispatch_semaphore_signal(sem);
            }];
            dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(10.0 * NSEC_PER_SEC)));
            return writer.status == AVAssetWriterStatusCompleted;
        }
        return false;
    }
}

bool gupt_rec_is_active(void) {
    pthread_mutex_lock(&g_rec_lock);
    bool v = g_rec_active;
    pthread_mutex_unlock(&g_rec_lock);
    return v;
}

bool gupt_rec_has_audio(void) {
    pthread_mutex_lock(&g_rec_lock);
    bool v = g_rec_has_audio;
    pthread_mutex_unlock(&g_rec_lock);
    return v;
}

uint64_t gupt_rec_video_frames(void) {
    pthread_mutex_lock(&g_rec_lock);
    uint64_t v = g_rec_video_frames;
    pthread_mutex_unlock(&g_rec_lock);
    return v;
}

uint64_t gupt_rec_audio_frames(void) {
    pthread_mutex_lock(&g_rec_lock);
    uint64_t v = g_rec_audio_frames;
    pthread_mutex_unlock(&g_rec_lock);
    return v;
}

const char* gupt_rec_last_error(void) { return g_rec_error; }
const char* gupt_rec_audio_notes(void) { return g_rec_notes; }

// ── Host Floating Red Dot Indicator (18x18, click-through, 6s auto-hide) ────

@interface GuptRedDotView : NSView
@end

@implementation GuptRedDotView
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    [[NSColor clearColor] setFill];
    NSRectFill(self.bounds);
    NSBezierPath* circle = [NSBezierPath bezierPathWithOvalInRect:self.bounds];
    [[NSColor colorWithCalibratedRed:0.86 green:0.12 blue:0.18 alpha:0.95] setFill];
    [circle fill];
}
@end

static NSWindow* g_red_dot_win = nil;
static NSTimer* g_red_dot_timer = nil;
static uint64_t g_red_dot_last_ns = 0;

void gupt_rec_banner_show(bool show) {
    g_red_dot_last_ns = now_monotonic_ns();
    dispatch_async(dispatch_get_main_queue(), ^{
        if (!show) {
            if (g_red_dot_win) [g_red_dot_win orderOut:nil];
            return;
        }
        if (!g_red_dot_win) {
            NSScreen* main = [NSScreen mainScreen];
            NSRect sf = main ? main.frame : NSMakeRect(0, 0, 1280, 720);
            NSRect frame = NSMakeRect(sf.origin.x + 12, sf.origin.y + sf.size.height - 30, 18, 18);
            g_red_dot_win = [[NSWindow alloc]
                initWithContentRect:frame
                          styleMask:NSWindowStyleMaskBorderless
                            backing:NSBackingStoreBuffered
                              defer:NO];
            g_red_dot_win.opaque = NO;
            g_red_dot_win.backgroundColor = [NSColor clearColor];
            g_red_dot_win.level = NSStatusWindowLevel;
            g_red_dot_win.ignoresMouseEvents = YES;
            g_red_dot_win.hasShadow = NO;
            g_red_dot_win.collectionBehavior =
                NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorStationary;
            g_red_dot_win.contentView = [[GuptRedDotView alloc] initWithFrame:NSMakeRect(0, 0, 18, 18)];
        }
        [g_red_dot_win orderFrontRegardless];
        if (!g_red_dot_timer) {
            g_red_dot_timer = [NSTimer scheduledTimerWithTimeInterval:1.0
                                                              repeats:YES
                                                                block:^(NSTimer* t) {
                                                                    (void)t;
                                                                    uint64_t age_ms = (now_monotonic_ns() - g_red_dot_last_ns) / 1000000ULL;
                                                                    if (g_red_dot_win && g_red_dot_win.isVisible && age_ms > 6000) {
                                                                        [g_red_dot_win orderOut:nil];
                                                                    }
                                                                }];
        }
    });
}

// ── Host Remote Audio Streaming (AudioData: 12) ─────────────────────────────

static pthread_mutex_t g_stream_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_stream_once_init = false;
static GuptPcmRing g_stream_mic_ring;
static GuptPcmRing g_stream_sys_ring;
static AVAudioEngine* g_stream_mic_engine = nil;
static id g_stream_sc_stream = nil;
static id g_stream_sc_delegate = nil;
static bool g_stream_active = false;
static bool g_stream_mic_on = false;
static bool g_stream_sys_on = false;
static char g_stream_notes[512] = {0};

bool gupt_audio_stream_start(bool include_mic, bool include_system) {
    @autoreleasepool {
        pthread_mutex_lock(&g_stream_lock);
        if (g_stream_active) {
            pthread_mutex_unlock(&g_stream_lock);
            return true;
        }
        if (!g_stream_once_init) {
            ring_init(&g_stream_mic_ring, kRingCapacitySamples);
            ring_init(&g_stream_sys_ring, kRingCapacitySamples);
            g_stream_once_init = true;
        }
        ring_clear(&g_stream_mic_ring);
        ring_clear(&g_stream_sys_ring);
        g_stream_notes[0] = '\0';

        NSMutableString* notes = [NSMutableString string];
        AVAudioEngine* mic = include_mic ? start_mic_capture_to_ring(&g_stream_mic_ring, notes) : nil;
        id scDel = nil;
        id sc = include_system ? start_system_audio_capture_to_ring(&g_stream_sys_ring, &scDel, notes) : nil;
        set_cstr(g_stream_notes, sizeof(g_stream_notes), notes);

        if (!mic && !sc) {
            pthread_mutex_unlock(&g_stream_lock);
            return false;
        }
        g_stream_mic_engine = mic;
        g_stream_sc_stream = sc;
        g_stream_sc_delegate = scDel;
        g_stream_mic_on = (mic != nil);
        g_stream_sys_on = (sc != nil);
        g_stream_active = true;
        pthread_mutex_unlock(&g_stream_lock);
        return true;
    }
}

void gupt_audio_stream_stop(void) {
    @autoreleasepool {
        pthread_mutex_lock(&g_stream_lock);
        if (!g_stream_active) {
            pthread_mutex_unlock(&g_stream_lock);
            return;
        }
        g_stream_active = false;
        AVAudioEngine* mic = g_stream_mic_engine;
        id sc = g_stream_sc_stream;
        g_stream_mic_engine = nil;
        g_stream_sc_stream = nil;
        g_stream_sc_delegate = nil;
        g_stream_mic_on = false;
        g_stream_sys_on = false;
        pthread_mutex_unlock(&g_stream_lock);

        if (mic) {
            [mic.inputNode removeTapOnBus:0];
            [mic stop];
        }
        if (sc) stop_sc_stream(sc);
    }
}

uint32_t gupt_audio_stream_pull(int16_t* out_pcm, uint32_t max_frames) {
    pthread_mutex_lock(&g_stream_lock);
    if (!g_stream_active || !out_pcm || max_frames == 0) {
        pthread_mutex_unlock(&g_stream_lock);
        return 0;
    }
    size_t maxSamples = (size_t)max_frames * kGuptChannels;
    int16_t* tmp = (int16_t*)calloc(maxSamples, sizeof(int16_t));
    if (!tmp) {
        pthread_mutex_unlock(&g_stream_lock);
        return 0;
    }
    memset(out_pcm, 0, maxSamples * sizeof(int16_t));
    size_t pulled = 0;
    if (g_stream_mic_on) {
        size_t got = ring_pop(&g_stream_mic_ring, tmp, maxSamples);
        for (size_t i = 0; i < got; ++i) out_pcm[i] = clamp_i16((int32_t)out_pcm[i] + (int32_t)tmp[i]);
        if (got > pulled) pulled = got;
    }
    if (g_stream_sys_on) {
        size_t got = ring_pop(&g_stream_sys_ring, tmp, maxSamples);
        for (size_t i = 0; i < got; ++i) out_pcm[i] = clamp_i16((int32_t)out_pcm[i] + (int32_t)tmp[i]);
        if (got > pulled) pulled = got;
    }
    free(tmp);
    pthread_mutex_unlock(&g_stream_lock);
    return (uint32_t)(pulled / kGuptChannels);
}

bool gupt_audio_stream_active(void) {
    pthread_mutex_lock(&g_stream_lock);
    bool v = g_stream_active;
    pthread_mutex_unlock(&g_stream_lock);
    return v;
}

const char* gupt_audio_stream_notes(void) { return g_stream_notes; }

// ── Client Remote Audio Playback (AVAudioEngine + AVAudioPlayerNode) ────────

static pthread_mutex_t g_play_lock = PTHREAD_MUTEX_INITIALIZER;
static AVAudioEngine* g_play_engine = nil;
static AVAudioPlayerNode* g_play_node = nil;
static AVAudioFormat* g_play_fmt = nil;
static uint32_t g_play_rate = 0;
static uint16_t g_play_channels = 0;

bool gupt_audio_play_pcm(
    uint32_t sample_rate,
    uint16_t channels,
    uint16_t bits_per_sample,
    const uint8_t* pcm_bytes,
    uint32_t byte_len
) {
    @autoreleasepool {
        if (!pcm_bytes || byte_len == 0 || bits_per_sample != 16 || channels == 0 || channels > 2 || sample_rate < 8000) {
            return false;
        }
        uint32_t frameBytes = (uint32_t)channels * 2;
        uint32_t frames = byte_len / frameBytes;
        if (frames == 0) return false;

        pthread_mutex_lock(&g_play_lock);
        if (!g_play_engine || g_play_rate != sample_rate || g_play_channels != channels) {
            if (g_play_node) [g_play_node stop];
            if (g_play_engine) [g_play_engine stop];
            g_play_engine = [[AVAudioEngine alloc] init];
            g_play_node = [[AVAudioPlayerNode alloc] init];
            g_play_fmt = [[AVAudioFormat alloc]
                initWithCommonFormat:AVAudioPCMFormatFloat32
                          sampleRate:sample_rate
                            channels:channels
                         interleaved:NO];
            [g_play_engine attachNode:g_play_node];
            [g_play_engine connect:g_play_node to:g_play_engine.mainMixerNode format:g_play_fmt];
            NSError* err = nil;
            if (![g_play_engine startAndReturnError:&err]) {
                g_play_engine = nil;
                g_play_node = nil;
                g_play_fmt = nil;
                pthread_mutex_unlock(&g_play_lock);
                return false;
            }
            [g_play_node play];
            g_play_rate = sample_rate;
            g_play_channels = channels;
        }

        AVAudioPCMBuffer* buf = [[AVAudioPCMBuffer alloc] initWithPCMFormat:g_play_fmt frameCapacity:frames];
        buf.frameLength = frames;
        const int16_t* samples = (const int16_t*)pcm_bytes;
        float* left = buf.floatChannelData[0];
        float* right = (channels >= 2) ? buf.floatChannelData[1] : NULL;
        for (uint32_t i = 0; i < frames; ++i) {
            left[i] = (float)samples[i * channels] / 32768.0f;
            if (right) right[i] = (float)samples[i * channels + 1] / 32768.0f;
        }
        [g_play_node scheduleBuffer:buf completionHandler:nil];
        pthread_mutex_unlock(&g_play_lock);
        return true;
    }
}

void gupt_audio_play_stop(void) {
    @autoreleasepool {
        pthread_mutex_lock(&g_play_lock);
        if (g_play_node) [g_play_node stop];
        if (g_play_engine) [g_play_engine stop];
        g_play_node = nil;
        g_play_engine = nil;
        g_play_fmt = nil;
        g_play_rate = 0;
        g_play_channels = 0;
        pthread_mutex_unlock(&g_play_lock);
    }
}
