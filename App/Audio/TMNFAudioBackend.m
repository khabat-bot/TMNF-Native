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

int tmnf_audio_backend_start(void) {
    TmnfAudioBackend *b = [TmnfAudioBackend shared];
    [b.lock lock];
    if (b.running) {
        [b.lock unlock];
        return 1;
    }
    @try {
        if (!backend_configure_session()) {
            [b.lock unlock];
            return 0;
        }
        b.engine = [[AVAudioEngine alloc] init];
        [b.idleSources removeAllObjects];
        /* 0.16.50: build the source voices before the engine starts so the
         * game never attaches or connects nodes to a running engine. */
        [b prewarmVoicePool:TMNF_AUDIO_VOICE_PREWARM];
        AVAudioFormat *outputFormat = [b.engine.outputNode outputFormatForBus:0];
        double outputRate = outputFormat ? outputFormat.sampleRate : 0.0;
        unsigned outputChannels = outputFormat ? (unsigned)outputFormat.channelCount : 0u;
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
            [b.lock unlock];
            return 0;
        }
        b.running = YES;
        tmnf_audio_backend_log([NSString stringWithFormat:@"[audio] AVAudioEngine running: output_rate=%.0f channels=%u session=playback mixable",
                                outputRate, outputChannels]);
    } @catch (NSException *ex) {
        tmnf_audio_backend_log([NSString stringWithFormat:@"[audio] audio start exception: %@", ex.reason ?: @"exception"]);
        b.running = NO;
        b.engine = nil;
    }
    int result = b.running ? 1 : 0;
    [b.lock unlock];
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
        [b.lock lock];
        is_running = (b.running && b.engine && b.engine.isRunning) ? 1 : 0;
        AVAudioFormat *fmt = b.engine ? [b.engine.outputNode outputFormatForBus:0] : nil;
        if (fmt) {
            out_rate = fmt.sampleRate;
            out_channels = (unsigned)fmt.channelCount;
        }
        [b.lock unlock];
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
 * whenever it is not running before scheduling/starting a player. */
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

void tmnf_audio_backend_shutdown(void) {
    TmnfAudioBackend *b = [TmnfAudioBackend shared];
    [b.lock lock];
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
        [b.clipCache removeAllObjects];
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
    } @catch (NSException *ex) {
        tmnf_audio_backend_log([NSString stringWithFormat:@"[audio] shutdown exception: %@", ex.reason ?: @"exception"]);
        b.running = NO;
    }
    [b.lock unlock];
}

int tmnf_audio_backend_play_single(uint32_t source_id, const TmnfAudioClip *clip,
                                   int looping, uint32_t generation) {
    TmnfAudioBackend *b = [TmnfAudioBackend shared];
    [b.lock lock];
    int ok = 0;
    @try {
        if (b.engine && clip) {
            TmnfBackendSource *src = [b sourceForId:source_id create:YES];
            AVAudioPCMBuffer *buffer = [b bufferForClip:clip];
            if (src && buffer && [b connectSource:src format:buffer.format] &&
                backend_ensure_engine_running(b)) {
                src.generation = generation;
                src.looping = looping != 0;
                [src.roundBuffers removeAllObjects];
                [src.player stop];
                AVAudioPlayerNodeBufferOptions options = looping
                    ? AVAudioPlayerNodeBufferLoops
                    : (AVAudioPlayerNodeBufferOptions)0;
                __weak TmnfAudioBackend *weakBackend = b;
                [src.player scheduleBuffer:buffer atTime:nil options:options completionHandler:^{
                    dispatch_async(dispatch_get_main_queue(), ^{
                        TmnfAudioBackend *strongBackend = weakBackend;
                        if (!strongBackend) return;
                        BOOL done = NO;
                        [strongBackend.lock lock];
                        TmnfBackendSource *s2 = strongBackend.sources[@(source_id)];
                        if (s2 && s2.generation == generation && !s2.looping) done = YES;
                        [strongBackend.lock unlock];
                        if (done) tmnf_audio_on_backend_finished(source_id, generation);
                    });
                }];
                [src.player play];
                ok = 1;
            }
        }
    } @catch (NSException *ex) {
        tmnf_audio_backend_log([NSString stringWithFormat:@"[audio] play failed: %@", ex.reason ?: @"exception"]);
        ok = 0;
    }
    [b.lock unlock];
    return ok;
}

int tmnf_audio_backend_play_queue(uint32_t source_id, const TmnfAudioClip *clips,
                                  int count, int looping, uint32_t generation) {
    TmnfAudioBackend *b = [TmnfAudioBackend shared];
    [b.lock lock];
    int ok = 0;
    @try {
        if (b.engine && clips && count > 0) {
            TmnfBackendSource *src = [b sourceForId:source_id create:YES];
            NSMutableArray<AVAudioPCMBuffer *> *buffers = [NSMutableArray array];
            AVAudioFormat *format = nil;
            uint32_t formatChannels = 0u;
            double formatRate = 0.0;
            for (int i = 0; src && i < count && i < 64; i++) {
                AVAudioPCMBuffer *buffer = [b bufferForClip:&clips[i]];
                if (!buffer) continue;
                uint32_t channels = (uint32_t)buffer.format.channelCount;
                double rate = buffer.format.sampleRate;
                if (!format) {
                    format = buffer.format;
                    formatChannels = channels;
                    formatRate = rate;
                }
                if (channels != formatChannels || rate != formatRate) {
                    tmnf_audio_backend_log(@"[audio] queue: mixed buffer formats skipped");
                    continue;
                }
                [buffers addObject:buffer];
            }
            if (src && format && buffers.count > 0 && [b connectSource:src format:format] &&
                backend_ensure_engine_running(b)) {
                src.generation = generation;
                src.looping = looping != 0;
                [src.player stop];
                [src.roundBuffers setArray:buffers];
                [b scheduleRoundForSource:src sourceId:source_id generation:generation];
                [src.player play];
                ok = 1;
            }
        }
    } @catch (NSException *ex) {
        tmnf_audio_backend_log([NSString stringWithFormat:@"[audio] queue play failed: %@", ex.reason ?: @"exception"]);
        ok = 0;
    }
    [b.lock unlock];
    return ok;
}

int tmnf_audio_backend_append_clip(uint32_t source_id, const TmnfAudioClip *clip,
                                   int looping, uint32_t generation) {
    TmnfAudioBackend *b = [TmnfAudioBackend shared];
    [b.lock lock];
    int ok = 0;
    @try {
        if (b.engine && clip) {
            TmnfBackendSource *src = b.sources[@(source_id)];
            AVAudioPCMBuffer *buffer = [b bufferForClip:clip];
            if (src && buffer && src.connected &&
                backend_ensure_engine_running(b) &&
                src.formatChannels == (uint32_t)buffer.format.channelCount &&
                src.formatRate == buffer.format.sampleRate) {
                src.looping = looping != 0;
                src.generation = generation;
                [b scheduleAppendedBuffer:buffer sourceId:source_id generation:generation];
                ok = 1;
            }
        }
    } @catch (NSException *ex) {
        tmnf_audio_backend_log([NSString stringWithFormat:@"[audio] append failed: %@", ex.reason ?: @"exception"]);
        ok = 0;
    }
    [b.lock unlock];
    return ok;
}

void tmnf_audio_backend_update_source(uint32_t source_id, float volume, float pitch, float pan) {
    TmnfAudioBackend *b = [TmnfAudioBackend shared];
    [b.lock lock];
    @try {
        if (b.running) {
            TmnfBackendSource *src = b.sources[@(source_id)];
            if (src) {
                src.player.volume = fmaxf(0.0f, fminf(1.0f, volume));
                src.player.pan = fmaxf(-1.0f, fminf(1.0f, pan));
                src.varispeed.rate = fmaxf(0.25f, fminf(4.0f, pitch));
            }
        }
    } @catch (NSException *ex) {
        (void)ex;
    }
    [b.lock unlock];
}

void tmnf_audio_backend_pause(uint32_t source_id, int paused) {
    TmnfAudioBackend *b = [TmnfAudioBackend shared];
    [b.lock lock];
    @try {
        if (b.running) {
            TmnfBackendSource *src = b.sources[@(source_id)];
            if (src) {
                if (paused) [src.player pause];
                else if (backend_ensure_engine_running(b)) [src.player play];
            }
        }
    } @catch (NSException *ex) {
        (void)ex;
    }
    [b.lock unlock];
}

/* 0.16.50: returns a voice chain to the pre-warmed pool as soon as its OpenAL
 * source stops, so the engine graph never changes during a race and the next
 * play takes a connected chain instead of stopping/restarting AVAudioEngine
 * (50-65 ms inside alSourcePlay in the 0.16.49 phone log). */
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

void tmnf_audio_backend_stop(uint32_t source_id) {
    TmnfAudioBackend *b = [TmnfAudioBackend shared];
    [b.lock lock];
    NSNumber *key = @(source_id);
    TmnfBackendSource *src = b.sources[key];
    if (src) {
        [b.sources removeObjectForKey:key];
        backend_release_voice(b, src);
    }
    [b.lock unlock];
}

void tmnf_audio_backend_destroy_source(uint32_t source_id) {
    TmnfAudioBackend *b = [TmnfAudioBackend shared];
    [b.lock lock];
    NSNumber *key = @(source_id);
    TmnfBackendSource *src = b.sources[key];
    if (src) {
        [b.sources removeObjectForKey:key];
        backend_release_voice(b, src);
    }
    [b.lock unlock];
}
