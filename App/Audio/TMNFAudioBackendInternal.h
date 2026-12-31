#ifndef TMNF_AUDIO_BACKEND_INTERNAL_H
#define TMNF_AUDIO_BACKEND_INTERNAL_H

#import <AVFoundation/AVFoundation.h>
#import <Foundation/Foundation.h>
#import <TargetConditionals.h>
#import "TMNFAudioBackend.h"

/* Shared between TMNFAudioMixer.m (nodes, conversion, scheduling) and
 * TMNFAudioBackend.m (engine, session and the C backend entry points). */

@interface TmnfAudioClipCacheEntry : NSObject
@property (nonatomic, assign) uint32_t revision;
@property (nonatomic, strong) AVAudioPCMBuffer *buffer;
@end

/* 0.16.51: gain/pitch/pan requests are coalesced per source and applied on the
 * audio work queue, never on the game thread. */
@interface TmnfAudioPendingParams : NSObject
@property (nonatomic, assign) float volume;
@property (nonatomic, assign) float pitch;
@property (nonatomic, assign) float pan;
@property (nonatomic, assign) BOOL scheduled;
@end

@interface TmnfBackendSource : NSObject
@property (nonatomic, strong) AVAudioPlayerNode *player;
@property (nonatomic, strong) AVAudioUnitVarispeed *varispeed;
@property (nonatomic, assign) uint32_t sourceId;
@property (nonatomic, assign) uint32_t formatChannels;
@property (nonatomic, assign) double formatRate;
@property (nonatomic, assign) BOOL everAttached;
@property (nonatomic, assign) BOOL connected;
@property (nonatomic, assign) BOOL looping;
@property (nonatomic, assign) uint32_t generation;
@property (nonatomic, strong) NSMutableArray<AVAudioPCMBuffer *> *roundBuffers;
/* 0.16.73: buffers of a queued stream that are still scheduled on the
 * player. A looping queued source replays its fixed round only while no
 * buffers have been appended; streaming sources wait for more instead of
 * repeating every chunk on top of the others. */
@property (nonatomic, assign) NSInteger scheduledBuffers;
@property (nonatomic, assign) BOOL streamed;
/* 0.16.74: the static buffer currently scheduled on a single-buffer source
 * and a token so a stale completion from before a loop change is ignored.
 * 0.16.76: scheduledLooping is the loop option the running pass was scheduled
 * with, so a loop change mid-pass can finish the pass or keep looping. */
@property (nonatomic, strong) AVAudioPCMBuffer *singleBuffer;
@property (nonatomic, assign) BOOL scheduledLooping;
@property (nonatomic, assign) uint32_t singleToken;
@end

@interface TmnfAudioBackend : NSObject
/* The engine, running flag and output format are read from the game thread
 * (C entry points and the self-test) while the work queue updates them, so
 * these properties use atomic accessors. */
@property (atomic, strong) AVAudioEngine *engine;
@property (nonatomic, strong) NSMutableDictionary<NSNumber *, TmnfBackendSource *> *sources;
/* 0.16.49: stopped source chains stay attached and connected so a new source
 * reuses one instead of stopping/reconnecting the engine mid-game. */
@property (nonatomic, strong) NSMutableArray<TmnfBackendSource *> *idleSources;
/* 0.16.49: converted canonical-format buffers, keyed by OpenAL buffer id and
 * checked against the buffer data revision. */
@property (nonatomic, strong) NSMutableDictionary<NSNumber *, TmnfAudioClipCacheEntry *> *clipCache;
/* 0.16.68: the clip cache is read/written while converting on the OpenAL
 * caller thread and cleared on the audio work queue during shutdown. */
@property (nonatomic, strong) NSLock *clipCacheLock;
@property (atomic, assign) BOOL running;
/* 0.16.51: all AVAudioEngine node work (play, stop, pause, schedule, graph
 * changes) runs on this serial queue. The OpenAL entry points convert the
 * clip and enqueue, then return at once: starting or stopping an
 * AVAudioPlayerNode on a running engine blocks for about one render quantum
 * (21 ms at 48 kHz), which stalled the game thread on every sound start. */
@property (nonatomic, strong) dispatch_queue_t workQueue;
@property (nonatomic, strong) NSLock *paramLock;
@property (nonatomic, strong) NSMutableDictionary<NSNumber *, TmnfAudioPendingParams *> *pendingParams;
@property (atomic, assign) double outputRate;
@property (atomic, assign) unsigned outputChannels;
/* 0.16.76: peak limiter placed after the main mixer so a sum of loud sources
 * does not clip the output, and the output level tap installed on the main
 * mixer for the [audio] mix log snapshot. */
@property (nonatomic, strong) AVAudioUnitEffect *outputLimiter;
@property (nonatomic, assign) BOOL levelTapInstalled;

/* 0.16.50: voices (player -> varispeed -> main mixer chains) are built
 * before the engine starts, because attaching and connecting a node to a
 * running AVAudioEngine leaves the new player unplayable until the engine is
 * restarted. A source takes a voice from the pool when it plays and returns
 * it when it stops, so the game never edits the graph. */
/* 0.16.74: the simulator's audio graph is slow and memory hungry to build, and
 * the self-test starts and stops the backend several times, so keep a small
 * pool there; a device gets the full 96/128 pool. */
#if TARGET_OS_SIMULATOR
#define TMNF_AUDIO_VOICE_PREWARM 16u
#define TMNF_AUDIO_VOICE_POOL_MAX 32u
#else
#define TMNF_AUDIO_VOICE_PREWARM 96u
#define TMNF_AUDIO_VOICE_POOL_MAX 128u
#endif

+ (instancetype)shared;
- (TmnfBackendSource *)sourceForId:(uint32_t)sid create:(BOOL)create;
- (AVAudioPCMBuffer *)bufferForClip:(const TmnfAudioClip *)clip;
- (BOOL)connectSource:(TmnfBackendSource *)src format:(AVAudioFormat *)format;
- (void)prewarmVoicePool:(NSUInteger)count;
- (void)scheduleSingleBuffer:(AVAudioPCMBuffer *)buffer source:(TmnfBackendSource *)src
                    sourceId:(uint32_t)sid generation:(uint32_t)gen looping:(BOOL)looping;
- (void)scheduleRoundForSource:(TmnfBackendSource *)src sourceId:(uint32_t)sid generation:(uint32_t)gen;
- (void)scheduleQueuedBuffer:(AVAudioPCMBuffer *)buffer source:(TmnfBackendSource *)src
                    sourceId:(uint32_t)sid generation:(uint32_t)gen;
@end

void tmnf_audio_backend_log(NSString *text);

#endif
