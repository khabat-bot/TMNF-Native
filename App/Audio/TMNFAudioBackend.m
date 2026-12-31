#import "TMNFAudioBackendInternal.h"
#include <stdio.h>

/* Engine, audio session and the C backend entry points. Every function is
 * safe to call when the engine is not running: it returns 0 and the C
 * front-end keeps its own silent-mode clock. */

static BOOL backend_configure_session(void) {
    AVAudioSession *session = [AVAudioSession sharedInstance];
    NSError *error = nil;
    /* 0.16.8: .playback (with mixWithOthers) is audible even when the iPhone
     * ring/silent switch is in silent mode. .ambient obeyed the switch, so
     * the menu music played silently on phones with the switch flipped. */
    BOOL ok = [session setCategory:AVAudioSessionCategoryPlayback
                       withOptions:AVAudioSessionCategoryOptionMixWithOthers
                             error:&error];
    if (!ok) {
        tmnf_audio_backend_log([NSString stringWithFormat:@"[audio] AVAudioSession setCategory failed: %@",
                                error.localizedDescription ?: @"error"]);
        return NO;
    }
    error = nil;
    ok = [session setActive:YES error:&error];
    if (!ok) {
        tmnf_audio_backend_log([NSString stringWithFormat:@"[audio] AVAudioSession setActive failed: %@",
                                error.localizedDescription ?: @"error"]);
        return NO;
    }
    return YES;
}

/* 0.16.73: headroom on the main mixer (the browser port's master gain is
 * 0.7). The game mixes a full-scale engine, tyres, surface, ambient and
 * music together; without headroom their sum clips at the output and some
 * map parts produce a loud distorted burst. */
static const float kTmnfMasterGain = 0.7f;

/* 0.16.51: the AVAudioEngine graph is driven only from the backend's serial
 * work queue. Starting or stopping an AVAudioPlayerNode on a running engine
 * blocks for about one output render quantum (21 ms at 48 kHz / 1024 frames):
 * the 0.16.50 phone log showed every alSourcePlay spending 15-24 ms inside the
 * backend, and a frame that started or stopped two or three sounds stalled
 * 40-70 ms. The OpenAL entry points now resolve the cached clip and enqueue
 * the node work, then return at once; the C front-end keeps its own source
 * state while the queue starts or stops the player. */

@interface TmnfAudioBackend (WorkQueue)
- (void)workPlaySingleSource:(uint32_t)sid buffer:(AVAudioPCMBuffer *)buffer
                     looping:(BOOL)looping generation:(uint32_t)generation
                      volume:(float)volume pitch:(float)pitch pan:(float)pan;
- (void)workPlayQueueSource:(uint32_t)sid buffers:(NSArray<AVAudioPCMBuffer *> *)buffers
                    looping:(BOOL)looping generation:(uint32_t)generation
                     volume:(float)volume pitch:(float)pitch pan:(float)pan;
- (void)workAppendClip:(AVAudioPCMBuffer *)buffer sourceId:(uint32_t)sid
               looping:(BOOL)looping generation:(uint32_t)generation;
- (void)workSetLoopingSource:(uint32_t)sid looping:(BOOL)looping;
- (void)workReleaseSource:(uint32_t)sid clearParams:(BOOL)clearParams;
- (void)workPauseSource:(uint32_t)sid paused:(BOOL)paused;
- (void)requestParamUpdate:(uint32_t)sid volume:(float)volume pitch:(float)pitch pan:(float)pan;
- (void)applyPendingParams:(uint32_t)sid;
- (void)applyPendingParamsToSource:(TmnfBackendSource *)src sourceId:(uint32_t)sid;
- (void)clearPendingParams:(uint32_t)sid;
@end

static int backend_start_on_worker(TmnfAudioBackend *b) {
    if (b.running) return 1;
    @try {
        if (!backend_configure_session()) return 0;
        b.engine = [[AVAudioEngine alloc] init];
        b.engine.mainMixerNode.outputVolume = kTmnfMasterGain;
        [b.idleSources removeAllObjects];
        [b.paramLock lock];
        [b.pendingParams removeAllObjects];
        [b.paramLock unlock];
        /* 0.16.50: build the source voices before the engine starts so the
         * game never attaches or connects nodes to a running engine. */
        [b prewarmVoicePool:TMNF_AUDIO_VOICE_PREWARM];
        AVAudioFormat *outputFormat = [b.engine.outputNode outputFormatForBus:0];
        b.outputRate = outputFormat ? outputFormat.sampleRate : 0.0;
        b.outputChannels = outputFormat ? (unsigned)outputFormat.channelCount : 0u;
        [b.engine prepare];
        NSError *error = nil;
        BOOL started = [b.engine startAndReturnError:&error];
        if (!started || !b.engine.isRunning) {
            tmnf_audio_backend_log([NSString stringWithFormat:@"[audio] AVAudioEngine start failed: %@",
                                    error.localizedDescription ?: @"not running"]);
            b.engine = nil;
            [[AVAudioSession sharedInstance] setActive:NO
                                           withOptions:AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation
                                                 error:nil];
            return 0;
        }
        b.running = YES;
        tmnf_audio_backend_log([NSString stringWithFormat:@"[audio] AVAudioEngine running: output_rate=%.0f channels=%u session=playback mixable",
                                b.outputRate, b.outputChannels]);
    } @catch (NSException *ex) {
        tmnf_audio_backend_log([NSString stringWithFormat:@"[audio] audio start exception: %@", ex.reason ?: @"exception"]);
        b.running = NO;
        b.engine = nil;
    }
    return b.running ? 1 : 0;
}

int tmnf_audio_backend_start(void) {
    TmnfAudioBackend *b = [TmnfAudioBackend shared];
    __block int result = 0;
    dispatch_sync(b.workQueue, ^{
        @autoreleasepool {
            result = backend_start_on_worker(b);
        }
    });
    return result;
}

int tmnf_audio_backend_is_running(void) {
    TmnfAudioBackend *b = [TmnfAudioBackend shared];
    return b.running ? 1 : 0;
}

/* 0.16.8: reports the current output setup for the audio self-test. Returns 1
 * when the AVAudioSession category is Playback (audible with the silent
 * switch on), and fills the engine running/output format details. */
int tmnf_audio_backend_output_setup(int *running, char *category, size_t cap,
                                    double *rate, unsigned *channels) {
    TmnfAudioBackend *b = [TmnfAudioBackend shared];
    int is_running = 0;
    double out_rate = 0.0;
    unsigned out_channels = 0u;
    BOOL playback = NO;
    @try {
        AVAudioSession *session = [AVAudioSession sharedInstance];
        playback = [session.category isEqualToString:AVAudioSessionCategoryPlayback];
        is_running = (b.running && b.engine) ? 1 : 0;
        out_rate = b.outputRate;
        out_channels = b.outputChannels;
    } @catch (NSException *ex) {
        (void)ex;
    }
    if (running) *running = is_running;
    if (rate) *rate = out_rate;
    if (channels) *channels = out_channels;
    if (category && cap > 0u) {
        snprintf(category, cap, "%s", playback ? "playback" : "other");
    }
    return playback ? 1 : 0;
}

/* 0.16.7: AVAudioEngine can stop on its own after the graph changes (a new
 * player/varispeed chain or a different clip format is connected) or while
 * no node is connected. Calling -play on a player whose engine is stopped
 * raises "player started when in a disconnected state". Restart the engine
 * whenever it is not running before scheduling/starting a player. Runs on the
 * work queue. */
static int backend_ensure_engine_running(TmnfAudioBackend *b) {
    if (!b || !b.engine) return 0;
    if (b.engine.isRunning) {
        b.running = YES;
        return 1;
    }
    @try {
        if (!backend_configure_session()) {
            b.running = NO;
            return 0;
        }
        NSError *error = nil;
        b.engine.mainMixerNode.outputVolume = kTmnfMasterGain;
        [b.engine prepare];
        BOOL started = [b.engine startAndReturnError:&error];
        if (!started || !b.engine.isRunning) {
            tmnf_audio_backend_log([NSString stringWithFormat:@"[audio] AVAudioEngine restart failed: %@",
                                    error.localizedDescription ?: @"not running"]);
            b.running = NO;
            return 0;
        }
        b.running = YES;
        tmnf_audio_note_backend_restart();
        tmnf_audio_backend_log(@"[audio] AVAudioEngine restarted");
        return 1;
    } @catch (NSException *ex) {
        tmnf_audio_backend_log([NSString stringWithFormat:@"[audio] AVAudioEngine restart exception: %@",
                                ex.reason ?: @"exception"]);
        b.running = NO;
        return 0;
    }
}

static void backend_shutdown_on_worker(TmnfAudioBackend *b) {
    @try {
        for (NSNumber *key in [b.sources allKeys]) {
            TmnfBackendSource *src = b.sources[key];
            @try {
                [src.player stop];
            } @catch (NSException *ex) {
                (void)ex;
            }
        }
        [b.sources removeAllObjects];
        [b.idleSources removeAllObjects];
        [b.clipCacheLock lock];
        [b.clipCache removeAllObjects];
        [b.clipCacheLock unlock];
        [b.paramLock lock];
        [b.pendingParams removeAllObjects];
        [b.paramLock unlock];
        if (b.engine) {
            @try {
                [b.engine stop];
            } @catch (NSException *ex) {
                (void)ex;
            }
            b.engine = nil;
        }
        if (b.running) {
            tmnf_audio_backend_log(@"[audio] engine stopped");
            @try {
                [[AVAudioSession sharedInstance] setActive:NO
                                               withOptions:AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation
                                                     error:nil];
            } @catch (NSException *ex) {
                (void)ex;
            }
        }
        b.running = NO;
        b.outputRate = 0.0;
        b.outputChannels = 0u;
    } @catch (NSException *ex) {
        tmnf_audio_backend_log([NSString stringWithFormat:@"[audio] shutdown exception: %@", ex.reason ?: @"exception"]);
        b.running = NO;
    }
}

void tmnf_audio_backend_shutdown(void) {
    TmnfAudioBackend *b = [TmnfAudioBackend shared];
    dispatch_sync(b.workQueue, ^{
        @autoreleasepool {
            backend_shutdown_on_worker(b);
        }
    });
}

/* 0.16.50: returns a voice chain to the pre-warmed pool as soon as its OpenAL
 * source stops, so the engine graph never changes during a race and the next
 * play takes a connected chain instead of stopping/restarting AVAudioEngine
 * (50-65 ms inside alSourcePlay in the 0.16.49 phone log). Runs on the work
 * queue. */
static void backend_release_voice(TmnfAudioBackend *b, TmnfBackendSource *src) {
    if (!b || !src) return;
    @try {
        [src.player stop];
        [src.roundBuffers removeAllObjects];
    } @catch (NSException *ex) {
        (void)ex;
    }
    src.generation += 1u;
    src.looping = NO;
    src.scheduledBuffers = 0;
    src.streamed = NO;
    src.singleBuffer = nil;
    src.singleToken += 1u;
    src.sourceId = 0u;
    BOOL pooled = NO;
    if (b.engine && src.connected && b.idleSources.count < TMNF_AUDIO_VOICE_POOL_MAX) {
        @try {
            [src.player reset];
            src.player.volume = 1.0f;
            src.player.pan = 0.0f;
            src.varispeed.rate = 1.0f;
            [b.idleSources addObject:src];
            pooled = YES;
        } @catch (NSException *ex) {
            (void)ex;
        }
    }
    if (!pooled) {
        @try {
            [src.player reset];
            if (src.everAttached && b.engine) {
                if (src.connected) {
                    [b.engine disconnectNodeOutput:src.player];
                    [b.engine disconnectNodeOutput:src.varispeed];
                    src.connected = NO;
                }
                [b.engine detachNode:src.player];
                [b.engine detachNode:src.varispeed];
                src.everAttached = NO;
            }
        } @catch (NSException *ex) {
            tmnf_audio_backend_log([NSString stringWithFormat:@"[audio] source free failed: %@", ex.reason ?: @"exception"]);
        }
    }
}

/* MARK: Work queue entry points */

static void backend_apply_params(TmnfBackendSource *src, float volume, float pitch, float pan) {
    if (!src) return;
    @try {
        src.player.volume = fmaxf(0.0f, fminf(1.0f, volume));
        src.player.pan = fmaxf(-1.0f, fminf(1.0f, pan));
        src.varispeed.rate = fmaxf(0.25f, fminf(4.0f, pitch));
    } @catch (NSException *ex) {
        (void)ex;
    }
}

@implementation TmnfAudioBackend (WorkQueue)

- (void)workPlaySingleSource:(uint32_t)sid buffer:(AVAudioPCMBuffer *)buffer
                     looping:(BOOL)looping generation:(uint32_t)generation
                      volume:(float)volume pitch:(float)pitch pan:(float)pan {
    BOOL started = NO;
    @try {
        if (self.engine && buffer) {
            TmnfBackendSource *src = [self sourceForId:sid create:YES];
            if (src && [self connectSource:src format:buffer.format] &&
                backend_ensure_engine_running(self)) {
                src.generation = generation;
                src.looping = looping;
                /* 0.16.75: the play call carries the start params, so a
                 * stop/release task queued behind it can never leave the
                 * reused voice at its default full volume. */
                backend_apply_params(src, volume, pitch, pan);
                [self applyPendingParamsToSource:src sourceId:sid];
                [self scheduleSingleBuffer:buffer source:src sourceId:sid
                                 generation:generation looping:looping];
                started = YES;
            }
        }
    } @catch (NSException *ex) {
        tmnf_audio_backend_log([NSString stringWithFormat:@"[audio] play failed: %@", ex.reason ?: @"exception"]);
    }
    /* The C front-end already moved the source to AL_PLAYING; if the voice
     * could not start, report it finished so the source does not stick. */
    if (!started) tmnf_audio_on_backend_finished(sid, generation);
}

- (void)workPlayQueueSource:(uint32_t)sid buffers:(NSArray<AVAudioPCMBuffer *> *)buffers
                    looping:(BOOL)looping generation:(uint32_t)generation
                     volume:(float)volume pitch:(float)pitch pan:(float)pan {
    BOOL started = NO;
    @try {
        AVAudioFormat *format = buffers.firstObject.format;
        if (self.engine && format && buffers.count > 0) {
            TmnfBackendSource *src = [self sourceForId:sid create:YES];
            if (src && [self connectSource:src format:format] &&
                backend_ensure_engine_running(self)) {
                src.generation = generation;
                src.looping = looping;
                src.scheduledBuffers = 0;
                src.streamed = NO;
                src.singleBuffer = nil;
                src.singleToken += 1u;
                [src.player stop];
                [src.roundBuffers setArray:buffers];
                backend_apply_params(src, volume, pitch, pan);
                [self applyPendingParamsToSource:src sourceId:sid];
                [self scheduleRoundForSource:src sourceId:sid generation:generation];
                [src.player play];
                started = YES;
            }
        }
    } @catch (NSException *ex) {
        tmnf_audio_backend_log([NSString stringWithFormat:@"[audio] queue play failed: %@", ex.reason ?: @"exception"]);
    }
    if (!started) tmnf_audio_on_backend_finished(sid, generation);
}

- (void)workAppendClip:(AVAudioPCMBuffer *)buffer sourceId:(uint32_t)sid
               looping:(BOOL)looping generation:(uint32_t)generation {
    @try {
        TmnfBackendSource *src = self.sources[@(sid)];
        if (src && buffer && src.connected &&
            backend_ensure_engine_running(self) &&
            src.formatChannels == (uint32_t)buffer.format.channelCount &&
            src.formatRate == buffer.format.sampleRate) {
            src.looping = looping;
            src.generation = generation;
            src.singleBuffer = nil;
            src.singleToken += 1u;
            src.streamed = YES;
            [self scheduleQueuedBuffer:buffer source:src sourceId:sid generation:generation];
        }
    } @catch (NSException *ex) {
        tmnf_audio_backend_log([NSString stringWithFormat:@"[audio] append failed: %@", ex.reason ?: @"exception"]);
    }
}

- (void)workSetLoopingSource:(uint32_t)sid looping:(BOOL)looping {
    TmnfBackendSource *src = self.sources[@(sid)];
    if (!src) return;
    if (src.singleBuffer != nil) {
        if (src.looping == looping) return;
        src.looping = looping;
        if (src.player.isPlaying) {
            [self scheduleSingleBuffer:src.singleBuffer source:src sourceId:sid
                            generation:src.generation looping:looping];
        }
        return;
    }
    /* Single-buffer loops carry their loop option on the scheduled buffer;
     * queued streams follow this flag for the next round or append. */
    if (src.scheduledBuffers > 0 || src.streamed || src.roundBuffers.count > 0) {
        BOOL wasLooping = src.looping;
        src.looping = looping;
        if (wasLooping && !looping && src.streamed && src.scheduledBuffers == 0) {
            tmnf_audio_on_backend_finished(sid, src.generation);
        }
    }
}

- (void)workReleaseSource:(uint32_t)sid clearParams:(BOOL)clearParams {
    /* 0.16.75: a stop followed by a play in the same game frame is a common
     * retrigger (surface loops, gear changes, impacts, whooshes). The play
     * already put the new sound's gain/pitch/pan in pendingParams before this
     * release task runs; clearing them here left the reused voice at its
     * default full volume, so the new sound played loud for its whole length
     * (the C side also skipped resending the same gain). Only a destroyed
     * source drops its pending values. */
    if (clearParams) [self clearPendingParams:sid];
    NSNumber *key = @(sid);
    TmnfBackendSource *src = self.sources[key];
    if (!src) return;
    [self.sources removeObjectForKey:key];
    backend_release_voice(self, src);
}

- (void)workPauseSource:(uint32_t)sid paused:(BOOL)paused {
    @try {
        TmnfBackendSource *src = self.sources[@(sid)];
        if (src) {
            if (paused) [src.player pause];
            else if (backend_ensure_engine_running(self)) [src.player play];
        }
    } @catch (NSException *ex) {
        (void)ex;
    }
}

/* MARK: Coalesced gain/pitch/pan updates */

- (void)clearPendingParams:(uint32_t)sid {
    [self.paramLock lock];
    [self.pendingParams removeObjectForKey:@(sid)];
    [self.paramLock unlock];
}

- (void)requestParamUpdate:(uint32_t)sid volume:(float)volume pitch:(float)pitch pan:(float)pan {
    NSNumber *key = @(sid);
    BOOL schedule = NO;
    [self.paramLock lock];
    TmnfAudioPendingParams *pp = self.pendingParams[key];
    if (!pp) {
        pp = [[TmnfAudioPendingParams alloc] init];
        self.pendingParams[key] = pp;
    }
    pp.volume = volume;
    pp.pitch = pitch;
    pp.pan = pan;
    if (!pp.scheduled) {
        pp.scheduled = YES;
        schedule = YES;
    }
    [self.paramLock unlock];
    if (schedule) {
        dispatch_async(self.workQueue, ^{
            @autoreleasepool {
                [self applyPendingParams:sid];
            }
        });
    }
}

- (void)applyPendingParamsToSource:(TmnfBackendSource *)src sourceId:(uint32_t)sid {
    if (!src) return;
    float volume = 1.0f, pitch = 1.0f, pan = 0.0f;
    BOOL have = NO;
    [self.paramLock lock];
    TmnfAudioPendingParams *pp = self.pendingParams[@(sid)];
    if (pp) {
        volume = pp.volume;
        pitch = pp.pitch;
        pan = pp.pan;
        have = YES;
    }
    [self.paramLock unlock];
    if (have) backend_apply_params(src, volume, pitch, pan);
}

- (void)applyPendingParams:(uint32_t)sid {
    NSNumber *key = @(sid);
    for (int pass = 0; pass < 4; pass++) {
        float volume = 1.0f, pitch = 1.0f, pan = 0.0f;
        BOOL have = NO;
        [self.paramLock lock];
        TmnfAudioPendingParams *pp = self.pendingParams[key];
        if (pp) {
            volume = pp.volume;
            pitch = pp.pitch;
            pan = pp.pan;
            pp.scheduled = NO;
            have = YES;
        }
        [self.paramLock unlock];
        if (!have) return;
        TmnfBackendSource *src = self.sources[key];
        if (!src) return;
        backend_apply_params(src, volume, pitch, pan);
        BOOL changed = NO;
        [self.paramLock lock];
        TmnfAudioPendingParams *pp2 = self.pendingParams[key];
        if (pp2 && (pp2.volume != volume || pp2.pitch != pitch || pp2.pan != pan)) {
            pp2.scheduled = YES;
            changed = YES;
        }
        [self.paramLock unlock];
        if (!changed) return;
    }
    /* The game keeps changing this source's parameters faster than the queue
     * drains; pick up the latest values on the next pass instead of spinning
     * here. */
    dispatch_async(self.workQueue, ^{
        @autoreleasepool {
            [self applyPendingParams:sid];
        }
    });
}

@end

/* MARK: C backend entry points */

int tmnf_audio_backend_play_single(uint32_t source_id, const TmnfAudioClip *clip,
                                   int looping, uint32_t generation,
                                   float volume, float pitch, float pan) {
    TmnfAudioBackend *b = [TmnfAudioBackend shared];
    if (!b.running || !b.engine || !clip) return 0;
    AVAudioPCMBuffer *buffer = [b bufferForClip:clip];
    if (!buffer) return 0;
    BOOL loops = looping != 0;
    dispatch_async(b.workQueue, ^{
        @autoreleasepool {
            [b workPlaySingleSource:source_id buffer:buffer looping:loops generation:generation
                             volume:volume pitch:pitch pan:pan];
        }
    });
    return 1;
}

int tmnf_audio_backend_play_queue(uint32_t source_id, const TmnfAudioClip *clips,
                                  int count, int looping, uint32_t generation,
                                  float volume, float pitch, float pan) {
    TmnfAudioBackend *b = [TmnfAudioBackend shared];
    if (!b.running || !b.engine || !clips || count <= 0) return 0;
    NSMutableArray<AVAudioPCMBuffer *> *buffers = [NSMutableArray array];
    AVAudioFormat *format = nil;
    for (int i = 0; i < count && i < 64; i++) {
        AVAudioPCMBuffer *buffer = [b bufferForClip:&clips[i]];
        if (!buffer) continue;
        if (!format) format = buffer.format;
        if (buffer.format.channelCount != format.channelCount ||
            buffer.format.sampleRate != format.sampleRate) {
            tmnf_audio_backend_log(@"[audio] queue: mixed buffer formats skipped");
            continue;
        }
        [buffers addObject:buffer];
    }
    if (!format || buffers.count == 0) return 0;
    NSArray<AVAudioPCMBuffer *> *round = [buffers copy];
    BOOL loops = looping != 0;
    dispatch_async(b.workQueue, ^{
        @autoreleasepool {
            [b workPlayQueueSource:source_id buffers:round looping:loops generation:generation
                            volume:volume pitch:pitch pan:pan];
        }
    });
    return 1;
}

int tmnf_audio_backend_append_clip(uint32_t source_id, const TmnfAudioClip *clip,
                                   int looping, uint32_t generation) {
    TmnfAudioBackend *b = [TmnfAudioBackend shared];
    if (!b.running || !b.engine || !clip) return 0;
    AVAudioPCMBuffer *buffer = [b bufferForClip:clip];
    if (!buffer) return 0;
    BOOL loops = looping != 0;
    dispatch_async(b.workQueue, ^{
        @autoreleasepool {
            [b workAppendClip:buffer sourceId:source_id looping:loops generation:generation];
        }
    });
    return 1;
}

void tmnf_audio_backend_update_source(uint32_t source_id, float volume, float pitch, float pan) {
    TmnfAudioBackend *b = [TmnfAudioBackend shared];
    if (!b.running) return;
    [b requestParamUpdate:source_id volume:volume pitch:pitch pan:pan];
}

void tmnf_audio_backend_set_looping(uint32_t source_id, int looping) {
    TmnfAudioBackend *b = [TmnfAudioBackend shared];
    BOOL loops = looping != 0;
    dispatch_async(b.workQueue, ^{
        @autoreleasepool {
            [b workSetLoopingSource:source_id looping:loops];
        }
    });
}

void tmnf_audio_backend_pause(uint32_t source_id, int paused) {
    TmnfAudioBackend *b = [TmnfAudioBackend shared];
    if (!b.running) return;
    BOOL pause = paused != 0;
    dispatch_async(b.workQueue, ^{
        @autoreleasepool {
            [b workPauseSource:source_id paused:pause];
        }
    });
}

void tmnf_audio_backend_stop(uint32_t source_id) {
    TmnfAudioBackend *b = [TmnfAudioBackend shared];
    dispatch_async(b.workQueue, ^{
        @autoreleasepool {
            [b workReleaseSource:source_id clearParams:NO];
        }
    });
}

void tmnf_audio_backend_destroy_source(uint32_t source_id) {
    TmnfAudioBackend *b = [TmnfAudioBackend shared];
    dispatch_async(b.workQueue, ^{
        @autoreleasepool {
            [b workReleaseSource:source_id clearParams:YES];
        }
    });
}

int tmnf_audio_backend_test_source_params(uint32_t source_id, float *volume,
                                          float *pitch, float *pan) {
    TmnfAudioBackend *b = [TmnfAudioBackend shared];
    __block int found = 0;
    __block float v = 0.0f, p = 1.0f, pn = 0.0f;
    dispatch_sync(b.workQueue, ^{
        @autoreleasepool {
            TmnfBackendSource *src = b.sources[@(source_id)];
            if (src && src.player && src.varispeed) {
                v = src.player.volume;
                p = src.varispeed.rate;
                pn = src.player.pan;
                found = 1;
            }
        }
    });
    if (volume) *volume = v;
    if (pitch) *pitch = p;
    if (pan) *pan = pn;
    return found;
}
