#import "TMNFAudioBackendInternal.h"
#import "TMNFAudio.h"
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

/* Nodes and scheduling. The C front-end owns the OpenAL state; these helpers
 * build the player -> varispeed -> main mixer chain and report completions
 * back through the tmnf_audio_on_backend_* callbacks. */

extern void tmnf_audio_log_line(const char *line);

void tmnf_audio_backend_log(NSString *text) {
    if (text.length == 0) return;
    tmnf_audio_log_line(text.UTF8String);
}

@implementation TmnfBackendSource
- (instancetype)init {
    self = [super init];
    if (self) {
        _player = [[AVAudioPlayerNode alloc] init];
        _varispeed = [[AVAudioUnitVarispeed alloc] init];
        _roundBuffers = [NSMutableArray array];
    }
    return self;
}
@end

@implementation TmnfAudioBackend
+ (instancetype)shared {
    static TmnfAudioBackend *shared = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        shared = [[TmnfAudioBackend alloc] init];
    });
    return shared;
}

- (instancetype)init {
    self = [super init];
    if (self) {
        _sources = [NSMutableDictionary dictionary];
        _lock = [[NSRecursiveLock alloc] init];
    }
    return self;
}

- (TmnfBackendSource *)sourceForId:(uint32_t)sid create:(BOOL)create {
    NSNumber *key = @(sid);
    TmnfBackendSource *src = self.sources[key];
    if (!src && create && self.engine) {
        src = [[TmnfBackendSource alloc] init];
        self.sources[key] = src;
    }
    return src;
}

/* Copies PCM into a float32 AVAudioPCMBuffer (mono/stereo, 8/16 bit, at the
 * clip sample rate). The engine mixer converts the sample rate if needed. */
- (AVAudioPCMBuffer *)bufferForClip:(const TmnfAudioClip *)clip {
    if (!clip || !clip->pcm || clip->bytes == 0) return nil;
    int channels;
    switch (clip->format) {
        case 0x1100:
        case 0x1101:
            channels = 1;
            break;
        case 0x1102:
        case 0x1103:
            channels = 2;
            break;
        default:
            return nil;
    }
    BOOL is16 = (clip->format == 0x1101 || clip->format == 0x1103);
    if (clip->rate < 4000 || clip->rate > 192000) return nil;
    size_t frameBytes = (size_t)channels * (is16 ? 2u : 1u);
    AVAudioFrameCount frames = (AVAudioFrameCount)(clip->bytes / frameBytes);
    if (frames == 0) return nil;
    AVAudioFormat *format = [[AVAudioFormat alloc] initWithCommonFormat:AVAudioPCMFormatFloat32
                                                             sampleRate:(double)clip->rate
                                                               channels:(AVAudioChannelCount)channels
                                                            interleaved:NO];
    if (!format) return nil;
    AVAudioPCMBuffer *buffer = [[AVAudioPCMBuffer alloc] initWithPCMFormat:format frameCapacity:frames];
    if (!buffer) return nil;
    buffer.frameLength = frames;
    float *const *out = buffer.floatChannelData;
    if (!out) return nil;
    const uint8_t *p = clip->pcm;
    AVAudioFrameCount i = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    const float scale16 = 1.0f / 32768.0f;
    const float scale8 = 1.0f / 128.0f;
    if (is16 && channels == 1) {
        float *dst = out[0];
        for (; i + 8u <= frames; i += 8u) {
            int16x8_t s = vld1q_s16((const int16_t *)(const void *)(p + (size_t)i * 2u));
            int32x4_t lo = vmovl_s16(vget_low_s16(s));
            int32x4_t hi = vmovl_s16(vget_high_s16(s));
            vst1q_f32(dst + i, vmulq_n_f32(vcvtq_f32_s32(lo), scale16));
            vst1q_f32(dst + i + 4u, vmulq_n_f32(vcvtq_f32_s32(hi), scale16));
        }
        for (; i < frames; i++) {
            size_t off = (size_t)i * 2u;
            int16_t value = (int16_t)((uint16_t)p[off] | ((uint16_t)p[off + 1u] << 8));
            dst[i] = (float)value * scale16;
        }
    } else if (is16 && channels == 2) {
        float *dl = out[0];
        float *dr = out[1];
        for (; i + 8u <= frames; i += 8u) {
            const int16_t *q = (const int16_t *)(const void *)(p + (size_t)i * 4u);
            int16x8x2_t d = vld2q_s16(q);
            int32x4_t l0 = vmovl_s16(vget_low_s16(d.val[0]));
            int32x4_t l1 = vmovl_s16(vget_high_s16(d.val[0]));
            int32x4_t r0 = vmovl_s16(vget_low_s16(d.val[1]));
            int32x4_t r1 = vmovl_s16(vget_high_s16(d.val[1]));
            vst1q_f32(dl + i, vmulq_n_f32(vcvtq_f32_s32(l0), scale16));
            vst1q_f32(dl + i + 4u, vmulq_n_f32(vcvtq_f32_s32(l1), scale16));
            vst1q_f32(dr + i, vmulq_n_f32(vcvtq_f32_s32(r0), scale16));
            vst1q_f32(dr + i + 4u, vmulq_n_f32(vcvtq_f32_s32(r1), scale16));
        }
        for (; i < frames; i++) {
            size_t off = (size_t)i * 4u;
            int16_t vl = (int16_t)((uint16_t)p[off] | ((uint16_t)p[off + 1u] << 8));
            int16_t vr = (int16_t)((uint16_t)p[off + 2u] | ((uint16_t)p[off + 3u] << 8));
            dl[i] = (float)vl * scale16;
            dr[i] = (float)vr * scale16;
        }
    } else if (!is16 && channels == 1) {
        float *dst = out[0];
        int16x8_t bias = vdupq_n_s16(128);
        for (; i + 8u <= frames; i += 8u) {
            uint8x8_t u = vld1_u8(p + i);
            int16x8_t s = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(u)), bias);
            vst1q_f32(dst + i, vmulq_n_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(s))), scale8));
            vst1q_f32(dst + i + 4u, vmulq_n_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(s))), scale8));
        }
        for (; i < frames; i++) dst[i] = ((float)p[i] - 128.0f) * scale8;
    } else {
        float *dl = out[0];
        float *dr = out[1];
        int16x8_t bias = vdupq_n_s16(128);
        for (; i + 8u <= frames; i += 8u) {
            uint8x8x2_t d = vld2_u8(p + (size_t)i * 2u);
            int16x8_t sl = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(d.val[0])), bias);
            int16x8_t sr = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(d.val[1])), bias);
            vst1q_f32(dl + i, vmulq_n_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(sl))), scale8));
            vst1q_f32(dl + i + 4u, vmulq_n_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(sl))), scale8));
            vst1q_f32(dr + i, vmulq_n_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(sr))), scale8));
            vst1q_f32(dr + i + 4u, vmulq_n_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(sr))), scale8));
        }
        for (; i < frames; i++) {
            size_t off = (size_t)i * 2u;
            dl[i] = ((float)p[off] - 128.0f) * scale8;
            dr[i] = ((float)p[off + 1u] - 128.0f) * scale8;
        }
    }
#else
    (void)i;
    for (int c = 0; c < channels; c++) {
        float *dst = out[c];
        if (is16) {
            for (AVAudioFrameCount k = 0; k < frames; k++) {
                size_t off = ((size_t)k * (size_t)channels + (size_t)c) * 2u;
                int16_t value = (int16_t)((uint16_t)p[off] | ((uint16_t)p[off + 1u] << 8));
                dst[k] = (float)value / 32768.0f;
            }
        } else {
            for (AVAudioFrameCount k = 0; k < frames; k++) {
                size_t off = (size_t)k * (size_t)channels + (size_t)c;
                dst[k] = ((float)p[off] - 128.0f) / 128.0f;
            }
        }
    }
#endif
    return buffer;
}

- (BOOL)connectSource:(TmnfBackendSource *)src format:(AVAudioFormat *)format {
    if (!src || !format || !self.engine) return NO;
    uint32_t channels = (uint32_t)format.channelCount;
    double rate = format.sampleRate;
    if (src.connected && src.formatChannels == channels && src.formatRate == rate) return YES;
    @try {
        BOOL wasRunning = self.engine.isRunning;
        /* 0.16.48: attach/connect upstream of the main mixer while the engine
         * keeps running, and only restart it if the graph change actually
         * stopped it. Stopping the whole AVAudioEngine for every new source
         * or clip format change blocked the game thread for tens of ms. */
        if (src.connected) {
            [self.engine disconnectNodeOutput:src.player];
            [self.engine disconnectNodeOutput:src.varispeed];
            src.connected = NO;
        }
        if (!src.everAttached) {
            [self.engine attachNode:src.player];
            [self.engine attachNode:src.varispeed];
            src.everAttached = YES;
        }
        [self.engine connect:src.player to:src.varispeed format:format];
        [self.engine connect:src.varispeed to:self.engine.mainMixerNode format:format];
        src.connected = YES;
        src.formatChannels = channels;
        src.formatRate = rate;
        if (wasRunning && !self.engine.isRunning) {
            NSError *error = nil;
            [self.engine prepare];
            if (![self.engine startAndReturnError:&error] || !self.engine.isRunning) {
                tmnf_audio_backend_log([NSString stringWithFormat:@"[audio] connect restart failed: %@",
                                        error.localizedDescription ?: @"not running"]);
                self.running = NO;
                src.connected = NO;
                return NO;
            }
            self.running = YES;
        } else if (self.engine.isRunning) {
            self.running = YES;
        }
        return YES;
    } @catch (NSException *ex) {
        tmnf_audio_backend_log([NSString stringWithFormat:@"[audio] connect failed: %@", ex.reason ?: @"exception"]);
        src.connected = NO;
        return NO;
    }
}

/* Schedules one round of a queued source. The last buffer of a looping
 * source starts the next round. */
- (void)scheduleRoundForSource:(TmnfBackendSource *)src sourceId:(uint32_t)sid generation:(uint32_t)gen {
    NSArray<AVAudioPCMBuffer *> *buffers = [src.roundBuffers copy];
    NSUInteger count = buffers.count;
    if (count == 0) return;
    __weak TmnfAudioBackend *weakBackend = self;
    for (NSUInteger i = 0; i < count; i++) {
        AVAudioPCMBuffer *buffer = buffers[i];
        BOOL isLast = (i == count - 1);
        [src.player scheduleBuffer:buffer atTime:nil options:(AVAudioPlayerNodeBufferOptions)0 completionHandler:^{
            dispatch_async(dispatch_get_main_queue(), ^{
                TmnfAudioBackend *strongBackend = weakBackend;
                if (!strongBackend) return;
                BOOL loopAgain = NO;
                BOOL done = NO;
                [strongBackend.lock lock];
                TmnfBackendSource *s2 = strongBackend.sources[@(sid)];
                if (s2 && s2.generation == gen) {
                    if (isLast && s2.looping) loopAgain = YES;
                    else if (isLast) done = YES;
                }
                [strongBackend.lock unlock];
                tmnf_audio_on_backend_buffer_done(sid, gen);
                if (loopAgain) {
                    [strongBackend.lock lock];
                    TmnfBackendSource *s3 = strongBackend.sources[@(sid)];
                    if (s3 && s3.generation == gen && s3.looping) {
                        [strongBackend scheduleRoundForSource:s3 sourceId:sid generation:gen];
                    }
                    [strongBackend.lock unlock];
                } else if (done) {
                    tmnf_audio_on_backend_finished(sid, gen);
                }
            });
        }];
    }
}

/* Schedules one clip that was queued while the source was already playing. */
- (void)scheduleAppendedBuffer:(AVAudioPCMBuffer *)buffer sourceId:(uint32_t)sid generation:(uint32_t)gen {
    TmnfBackendSource *src = self.sources[@(sid)];
    if (!src) return;
    __weak TmnfAudioBackend *weakBackend = self;
    [src.player scheduleBuffer:buffer atTime:nil options:(AVAudioPlayerNodeBufferOptions)0 completionHandler:^{
        dispatch_async(dispatch_get_main_queue(), ^{
            TmnfAudioBackend *strongBackend = weakBackend;
            if (!strongBackend) return;
            BOOL again = NO;
            BOOL done = NO;
            [strongBackend.lock lock];
            TmnfBackendSource *s2 = strongBackend.sources[@(sid)];
            if (s2 && s2.generation == gen) {
                if (s2.looping) again = YES;
                else done = YES;
            }
            [strongBackend.lock unlock];
            tmnf_audio_on_backend_buffer_done(sid, gen);
            if (again) {
                [strongBackend.lock lock];
                TmnfBackendSource *s3 = strongBackend.sources[@(sid)];
                if (s3 && s3.generation == gen && s3.looping) {
                    [strongBackend scheduleAppendedBuffer:buffer sourceId:sid generation:gen];
                }
                [strongBackend.lock unlock];
            } else if (done) {
                tmnf_audio_on_backend_finished(sid, gen);
            }
        });
    }];
}
@end
