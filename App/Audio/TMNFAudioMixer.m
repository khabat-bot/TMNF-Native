#import "TMNFAudioBackendInternal.h"
#import "TMNFAudio.h"
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

/* Nodes and scheduling. The C front-end owns the OpenAL state; these helpers
 * build the player -> varispeed -> main mixer chain and report completions
 * back through the tmnf_audio_on_backend_* callbacks. */

extern void tmnf_audio_log_line(const char *line);

/* 0.16.49: every clip becomes float32 stereo 44.1 kHz. A source could be
 * reused by the game for clips with different channel counts/rates, which
 * made connectSource: stop, reconnect and restart the whole AVAudioEngine on
 * the game thread; with one canonical format a source connects once and all
 * later plays reuse the graph. Sample-rate conversion is linear interpolation
 * (only 22050/11025/rare rates differ from 44.1 kHz). */
static const double kTmnfCanonicalRate = 44100.0;
static const AVAudioChannelCount kTmnfCanonicalChannels = 2;
#define TMNF_CLIP_CACHE_MAX 128u
#define TMNF_CLIP_MAX_FRAMES 8000000ull

static AVAudioFormat *tmnf_canonical_format(void) {
    static AVAudioFormat *format = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        format = [[AVAudioFormat alloc] initWithCommonFormat:AVAudioPCMFormatFloat32
                                                 sampleRate:kTmnfCanonicalRate
                                                   channels:kTmnfCanonicalChannels
                                                interleaved:NO];
    });
    return format;
}

static inline float tmnf_pcm_sample(const uint8_t *p, uint64_t frame, int channels, BOOL is16, int ch) {
    size_t frameBytes = (size_t)channels * (is16 ? 2u : 1u);
    const uint8_t *q = p + (size_t)frame * frameBytes;
    size_t ci = channels == 1 ? 0u : (size_t)ch;
    if (is16) {
        size_t o = ci * 2u;
        int16_t s = (int16_t)((uint16_t)q[o] | ((uint16_t)q[o + 1u] << 8));
        return (float)s * (1.0f / 32768.0f);
    }
    return ((float)q[ci] - 128.0f) * (1.0f / 128.0f);
}

void tmnf_audio_backend_log(NSString *text) {
    if (text.length == 0) return;
    tmnf_audio_log_line(text.UTF8String);
}

@implementation TmnfAudioClipCacheEntry
@end

@implementation TmnfAudioPendingParams
@end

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
        _idleSources = [NSMutableArray array];
        _clipCache = [NSMutableDictionary dictionary];
        _clipCacheLock = [[NSLock alloc] init];
        _pendingParams = [NSMutableDictionary dictionary];
        _paramLock = [[NSLock alloc] init];
        _workQueue = dispatch_queue_create("com.khabat.tmnf.native.audio", DISPATCH_QUEUE_SERIAL);
    }
    return self;
}

- (TmnfBackendSource *)sourceForId:(uint32_t)sid create:(BOOL)create {
    NSNumber *key = @(sid);
    TmnfBackendSource *src = self.sources[key];
    if (!src && create && self.engine) {
        if (self.idleSources.count > 0) {
            src = self.idleSources.lastObject;
            [self.idleSources removeLastObject];
            @try {
                [src.player stop];
                src.player.volume = 1.0f;
                src.player.pan = 0.0f;
                src.varispeed.rate = 1.0f;
            } @catch (NSException *ex) {
                (void)ex;
            }
            src.looping = NO;
            src.generation = 0u;
            src.scheduledBuffers = 0;
            src.streamed = NO;
            src.singleBuffer = nil;
            src.scheduledLooping = NO;
            src.singleToken += 1u;
            [src.roundBuffers removeAllObjects];
        } else {
            src = [[TmnfBackendSource alloc] init];
        }
        src.sourceId = sid;
        self.sources[key] = src;
    }
    return src;
}

/* Copies PCM into a canonical float32 stereo 44.1 kHz AVAudioPCMBuffer
 * (mono/stereo, 8/16 bit). Mixing down/up and resampling here keeps every
 * source node on the same connection format so AVAudioEngine's graph never
 * changes after a source is connected. */
- (AVAudioPCMBuffer *)bufferForClip:(const TmnfAudioClip *)clip {
    if (!clip || !clip->pcm || clip->bytes == 0) return nil;
    if (clip->buffer_id != 0u) {
        AVAudioPCMBuffer *cached = nil;
        [self.clipCacheLock lock];
        TmnfAudioClipCacheEntry *entry = self.clipCache[@(clip->buffer_id)];
        if (entry && entry.revision == clip->revision && entry.buffer) cached = entry.buffer;
        [self.clipCacheLock unlock];
        if (cached) return cached;
    }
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
    uint64_t inFrames64 = (uint64_t)(clip->bytes / frameBytes);
    if (inFrames64 == 0u) return nil;
    uint64_t outFrames64;
    if (clip->rate == (int)kTmnfCanonicalRate) {
        outFrames64 = inFrames64;
    } else {
        outFrames64 = (inFrames64 * (uint64_t)kTmnfCanonicalRate + (uint64_t)clip->rate / 2u) /
                      (uint64_t)clip->rate;
        if (outFrames64 == 0u) outFrames64 = 1u;
    }
    if (outFrames64 > TMNF_CLIP_MAX_FRAMES) return nil;
    AVAudioFrameCount frames = (AVAudioFrameCount)outFrames64;
    AVAudioFormat *format = tmnf_canonical_format();
    if (!format) return nil;
    AVAudioPCMBuffer *buffer = [[AVAudioPCMBuffer alloc] initWithPCMFormat:format frameCapacity:frames];
    if (!buffer) return nil;
    buffer.frameLength = frames;
    float *const *out = buffer.floatChannelData;
    if (!out || !out[0] || !out[1]) return nil;
    float *dl = out[0];
    float *dr = out[1];
    const uint8_t *p = clip->pcm;
    if (clip->rate == (int)kTmnfCanonicalRate) {
        AVAudioFrameCount i = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
        const float scale16 = 1.0f / 32768.0f;
        const float scale8 = 1.0f / 128.0f;
        if (is16 && channels == 1) {
            for (; i + 8u <= frames; i += 8u) {
                int16x8_t s = vld1q_s16((const int16_t *)(const void *)(p + (size_t)i * 2u));
                float32x4_t lo = vmulq_n_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(s))), scale16);
                float32x4_t hi = vmulq_n_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(s))), scale16);
                vst1q_f32(dl + i, lo);
                vst1q_f32(dl + i + 4u, hi);
                vst1q_f32(dr + i, lo);
                vst1q_f32(dr + i + 4u, hi);
            }
            for (; i < frames; i++) {
                size_t off = (size_t)i * 2u;
                int16_t value = (int16_t)((uint16_t)p[off] | ((uint16_t)p[off + 1u] << 8));
                float v = (float)value * scale16;
                dl[i] = v;
                dr[i] = v;
            }
        } else if (is16 && channels == 2) {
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
            int16x8_t bias = vdupq_n_s16(128);
            for (; i + 8u <= frames; i += 8u) {
                uint8x8_t u = vld1_u8(p + i);
                int16x8_t s = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(u)), bias);
                float32x4_t lo = vmulq_n_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(s))), scale8);
                float32x4_t hi = vmulq_n_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(s))), scale8);
                vst1q_f32(dl + i, lo);
                vst1q_f32(dl + i + 4u, hi);
                vst1q_f32(dr + i, lo);
                vst1q_f32(dr + i + 4u, hi);
            }
            for (; i < frames; i++) {
                float v = ((float)p[i] - 128.0f) * scale8;
                dl[i] = v;
                dr[i] = v;
            }
        } else {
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
        for (; i < frames; i++) {
            float l = tmnf_pcm_sample(p, (uint64_t)i, channels, is16, 0);
            float r = channels == 1 ? l : tmnf_pcm_sample(p, (uint64_t)i, channels, is16, 1);
            dl[i] = l;
            dr[i] = r;
        }
#endif
    } else {
        double step = (double)clip->rate / kTmnfCanonicalRate;
        for (AVAudioFrameCount k = 0; k < frames; k++) {
            double pos = (double)k * step;
            uint64_t i0 = (uint64_t)pos;
            if (i0 >= inFrames64) i0 = inFrames64 - 1u;
            uint64_t i1 = (i0 + 1u < inFrames64) ? (i0 + 1u) : i0;
            float frac = (i1 == i0) ? 0.0f : (float)(pos - (double)i0);
            float l0 = tmnf_pcm_sample(p, i0, channels, is16, 0);
            float r0 = channels == 1 ? l0 : tmnf_pcm_sample(p, i0, channels, is16, 1);
            if (i1 == i0) {
                dl[k] = l0;
                dr[k] = r0;
            } else {
                float l1 = tmnf_pcm_sample(p, i1, channels, is16, 0);
                float r1 = channels == 1 ? l1 : tmnf_pcm_sample(p, i1, channels, is16, 1);
                dl[k] = l0 + (l1 - l0) * frac;
                dr[k] = r0 + (r1 - r0) * frac;
            }
        }
    }
    if (clip->buffer_id != 0u) {
        TmnfAudioClipCacheEntry *entry = [[TmnfAudioClipCacheEntry alloc] init];
        entry.revision = clip->revision;
        entry.buffer = buffer;
        [self.clipCacheLock lock];
        if (self.clipCache.count >= TMNF_CLIP_CACHE_MAX) [self.clipCache removeAllObjects];
        self.clipCache[@(clip->buffer_id)] = entry;
        [self.clipCacheLock unlock];
    }
    return buffer;
}

/* 0.16.50: called from backend_start before the engine starts. Builds the
 * whole pool of player -> varispeed -> main mixer chains up front so a source
 * that plays during a race just takes a connected voice: attaching or
 * connecting a node while AVAudioEngine is running leaves the new player
 * unplayable until the engine restarts (the old stop/connect/start path). */
- (void)prewarmVoicePool:(NSUInteger)count {
    AVAudioFormat *format = tmnf_canonical_format();
    if (!self.engine || !format) return;
    NSUInteger made = 0;
    for (NSUInteger i = 0; i < count; i++) {
        TmnfBackendSource *src = [[TmnfBackendSource alloc] init];
        @try {
            [self.engine attachNode:src.player];
            [self.engine attachNode:src.varispeed];
            [self.engine connect:src.player to:src.varispeed format:format];
            [self.engine connect:src.varispeed to:self.engine.mainMixerNode format:format];
            src.everAttached = YES;
            src.connected = YES;
            src.formatChannels = (uint32_t)format.channelCount;
            src.formatRate = format.sampleRate;
            [self.idleSources addObject:src];
            made++;
        } @catch (NSException *ex) {
            tmnf_audio_backend_log([NSString stringWithFormat:@"[audio] prewarm voice %lu failed: %@",
                                    (unsigned long)i, ex.reason ?: @"exception"]);
            break;
        }
    }
    tmnf_audio_backend_log([NSString stringWithFormat:@"[audio] voice pool pre-warmed: %lu chains",
                            (unsigned long)made]);
}

- (BOOL)connectSource:(TmnfBackendSource *)src format:(AVAudioFormat *)format {
    if (!src || !format || !self.engine) return NO;
    uint32_t channels = (uint32_t)format.channelCount;
    double rate = format.sampleRate;
    if (src.connected && src.formatChannels == channels && src.formatRate == rate) return YES;
    BOOL formatChanged = src.connected && (src.formatChannels != channels || src.formatRate != rate);
    @try {
        /* Normal sources come from the pre-warmed pool already connected with
         * the canonical format and return above. This path only runs for a
         * chain created when the pool was empty or a format changed: stop,
         * reconnect and restart, the flow that leaves the new player playable
         * (live attach on a running engine raises in -play). */
        BOOL restart = self.running || self.engine.isRunning;
        if (self.engine.isRunning) [self.engine stop];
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
        if (restart) {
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
        }
        tmnf_audio_note_backend_connect(restart ? 1 : 0);
        static int connect_logs = 0;
        if (connect_logs < 16) {
            connect_logs++;
            tmnf_audio_backend_log([NSString stringWithFormat:
                @"[audio] connect source=%u channels=%u rate=%.0f formatChanged=%d restart=%d",
                src.sourceId, channels, rate, formatChanged ? 1 : 0, restart ? 1 : 0]);
        }
        return YES;
    } @catch (NSException *ex) {
        tmnf_audio_backend_log([NSString stringWithFormat:@"[audio] connect failed: %@", ex.reason ?: @"exception"]);
        src.connected = NO;
        return NO;
    }
}

/* Schedules one pass of a static single-buffer source. `buffer` is what plays
 * this pass (the whole clip, or the remaining tail when looping was turned off
 * mid-pass); the full clip stays in src.singleBuffer. The token lets a stale
 * completion from before a reschedule be ignored. */
- (void)scheduleSingleBuffer:(AVAudioPCMBuffer *)buffer source:(TmnfBackendSource *)src
                    sourceId:(uint32_t)sid generation:(uint32_t)gen looping:(BOOL)looping {
    if (!buffer || !src) return;
    src.singleToken += 1u;
    uint32_t token = src.singleToken;
    src.scheduledBuffers = 0;
    src.streamed = NO;
    src.scheduledLooping = looping;
    [src.roundBuffers removeAllObjects];
    [src.player stop];
    dispatch_queue_t queue = self.workQueue;
    __weak TmnfAudioBackend *weakBackend = self;
    AVAudioPlayerNodeBufferOptions options = looping
        ? AVAudioPlayerNodeBufferLoops
        : (AVAudioPlayerNodeBufferOptions)0;
    [src.player scheduleBuffer:buffer atTime:nil options:options completionHandler:^{
        dispatch_async(queue, ^{
            @autoreleasepool {
                TmnfAudioBackend *strongBackend = weakBackend;
                if (!strongBackend) return;
                TmnfBackendSource *s2 = strongBackend.sources[@(sid)];
                if (!s2 || s2.generation != gen || s2.singleToken != token) return;
                /* 0.16.76: a completion only matters while the source loops
                 * off; AL_LOOPING may have been turned on while this
                 * non-looping pass was playing, in which case it starts
                 * looping at the pass end instead of stopping. */
                if (!s2.looping) {
                    tmnf_audio_on_backend_finished(sid, gen);
                } else if (!looping && s2.singleBuffer != nil) {
                    [strongBackend scheduleSingleBuffer:s2.singleBuffer source:s2 sourceId:sid
                                             generation:gen looping:YES];
                }
            }
        });
    }];
    [src.player play];
}

/* Schedules one buffer of a queued source. The source's scheduledBuffers
 * count decides when the stream is empty: a fixed round with looping set
 * starts its next round then, a streamed source with looping set stays
 * playing and waits for appended buffers, and a non-looping source reports
 * that it finished. Completions hop to the work queue so the source
 * dictionary is only ever touched there. */
- (void)scheduleQueuedBuffer:(AVAudioPCMBuffer *)buffer source:(TmnfBackendSource *)src
                    sourceId:(uint32_t)sid generation:(uint32_t)gen {
    if (!buffer || !src) return;
    src.scheduledBuffers += 1;
    dispatch_queue_t queue = self.workQueue;
    __weak TmnfAudioBackend *weakBackend = self;
    [src.player scheduleBuffer:buffer atTime:nil options:(AVAudioPlayerNodeBufferOptions)0 completionHandler:^{
        dispatch_async(queue, ^{
            @autoreleasepool {
                TmnfAudioBackend *strongBackend = weakBackend;
                if (!strongBackend) return;
                TmnfBackendSource *s2 = strongBackend.sources[@(sid)];
                BOOL current = (s2 && s2.generation == gen);
                if (current && s2.scheduledBuffers > 0) s2.scheduledBuffers -= 1;
                tmnf_audio_on_backend_buffer_done(sid, gen);
                if (!current || s2.scheduledBuffers > 0) return;
                if (s2.looping && !s2.streamed) {
                    [strongBackend scheduleRoundForSource:s2 sourceId:sid generation:gen];
                } else if (!s2.looping) {
                    tmnf_audio_on_backend_finished(sid, gen);
                }
                /* A looping stream waits for its next appended buffers here;
                 * repeating the chunk or the initial round would layer old
                 * audio on top of the new stream. */
            }
        });
    }];
}

/* Schedules one round of a fixed queued source. Used for the initial queue
 * when the source starts and for a looping fixed round when it wraps. */
- (void)scheduleRoundForSource:(TmnfBackendSource *)src sourceId:(uint32_t)sid generation:(uint32_t)gen {
    NSArray<AVAudioPCMBuffer *> *buffers = [src.roundBuffers copy];
    for (AVAudioPCMBuffer *buffer in buffers) {
        [self scheduleQueuedBuffer:buffer source:src sourceId:sid generation:gen];
    }
}
@end
