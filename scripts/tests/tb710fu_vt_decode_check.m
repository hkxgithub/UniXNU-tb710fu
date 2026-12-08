// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <AVFoundation/AVFoundation.h>
#import <VideoToolbox/VideoToolbox.h>
#include <dispatch/dispatch.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>

struct DecodeCounts {
    atomic_uint pictures;
    atomic_uint errors;
};

static void picture(void *context, void *sample, OSStatus status, VTDecodeInfoFlags flags,
                    CVImageBufferRef image, CMTime pts, CMTime duration)
{
    (void)sample;
    (void)pts;
    (void)duration;
    struct DecodeCounts *counts = context;
    if (status != noErr || (flags & kVTDecodeInfo_FrameDropped) || !image)
        atomic_fetch_add_explicit(&counts->errors, 1u, memory_order_relaxed);
    else
        atomic_fetch_add_explicit(&counts->pictures, 1u, memory_order_relaxed);
}

static AVAssetTrack *video_track(AVURLAsset *asset)
{
    __block AVAssetTrack *track = nil;
    dispatch_semaphore_t ready = dispatch_semaphore_create(0);
    [asset loadTracksWithMediaType:AVMediaTypeVideo
                 completionHandler:^(NSArray<AVAssetTrack *> *tracks, NSError *error) {
        if (error) fprintf(stderr, "%s\n", error.localizedDescription.UTF8String);
        track = tracks.firstObject;
        dispatch_semaphore_signal(ready);
    }];
    if (dispatch_semaphore_wait(ready, dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC))) return nil;
    return track;
}

static int verify_clip(NSString *path)
{
    AVURLAsset *asset = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:path] options:nil];
    AVAssetTrack *track = video_track(asset);
    if (!track) {
        fputs("Could not load a video track\n", stderr);
        return 1;
    }

    AVAssetReader *reader = [[AVAssetReader alloc] initWithAsset:asset error:NULL];
    AVAssetReaderTrackOutput *output = [[AVAssetReaderTrackOutput alloc] initWithTrack:track
                                                                      outputSettings:nil];
    if (!reader || ![reader canAddOutput:output]) {
        fputs("Could not open the compressed video samples\n", stderr);
        return 1;
    }
    [reader addOutput:output];
    if (![reader startReading]) {
        fputs("Could not read the compressed video samples\n", stderr);
        return 1;
    }

    struct DecodeCounts counts = {0};
    VTDecompressionSessionRef decoder = NULL;
    OSStatus status = noErr;
    unsigned submitted = 0;
    unsigned accepted = 0;

    CMSampleBufferRef sample;
    while ((sample = [output copyNextSampleBuffer]) != NULL) {
        if (!decoder) {
            CMFormatDescriptionRef format = CMSampleBufferGetFormatDescription(sample);
            const FourCharCode codec = format ? CMFormatDescriptionGetMediaSubType(format) : 0u;
            if (codec != kCMVideoCodecType_H264 && codec != kCMVideoCodecType_HEVC) {
                fputs("Use an H.264 or HEVC clip\n", stderr);
                CFRelease(sample);
                return 1;
            }
            NSDictionary *requireHardware = @{
                (__bridge NSString *)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder: @YES,
            };
            VTDecompressionOutputCallbackRecord callback = {picture, &counts};
            status = VTDecompressionSessionCreate(kCFAllocatorDefault, format,
                (__bridge CFDictionaryRef)requireHardware, NULL, &callback, &decoder);
            if (status != noErr) {
                CFRelease(sample);
                break;
            }
        }

        ++submitted;
        status = VTDecompressionSessionDecodeFrame(decoder, sample,
            kVTDecodeFrame_EnableAsynchronousDecompression | kVTDecodeFrame_EnableTemporalProcessing,
            NULL, NULL);
        accepted += (unsigned)CMSampleBufferGetNumSamples(sample);
        CFRelease(sample);
        if (status != noErr) break;
    }

    bool hardware = false;
    if (decoder) {
        const OSStatus flushed = VTDecompressionSessionFinishDelayedFrames(decoder);
        const OSStatus waited = VTDecompressionSessionWaitForAsynchronousFrames(decoder);
        if (status == noErr) status = flushed != noErr ? flushed : waited;
        CFTypeRef property = NULL;
        if (VTSessionCopyProperty(decoder, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder,
                                  kCFAllocatorDefault, &property) == noErr && property)
            hardware = CFEqual(property, kCFBooleanTrue);
        if (property) CFRelease(property);
        VTDecompressionSessionInvalidate(decoder);
        CFRelease(decoder);
    }
    const unsigned decoded = atomic_load_explicit(&counts.pictures, memory_order_relaxed);
    const unsigned errors = atomic_load_explicit(&counts.errors, memory_order_relaxed);
    printf("hardware=%d submitted=%u input_frames=%u decoded=%u callback_errors=%u status=%d\n",
           hardware, submitted, accepted, decoded, errors, status);
    return hardware && status == noErr && reader.status == AVAssetReaderStatusCompleted &&
           accepted > 0 && decoded == accepted && errors == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fputs("Usage: tb710fu-vt-decode-check SHORT_H264_OR_HEVC_CLIP\n", stderr);
        return 2;
    }
    @autoreleasepool {
        NSString *path = [NSString stringWithUTF8String:argv[1]];
        return path ? verify_clip(path) : 2;
    }
}
