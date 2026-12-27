#ifndef TMNF_AUDIO_BACKEND_INTERNAL_H
#define TMNF_AUDIO_BACKEND_INTERNAL_H

#import <AVFoundation/AVFoundation.h>
#import <Foundation/Foundation.h>
#import "TMNFAudioBackend.h"

/* Shared between TMNFAudioMixer.m (nodes, conversion, scheduling) and
 * TMNFAudioBackend.m (engine, session and the C backend entry points). */

@interface TmnfBackendSource : NSObject
@property (nonatomic, strong) AVAudioPlayerNode *player;
@property (nonatomic, strong) AVAudioUnitVarispeed *varispeed;
@property (nonatomic, assign) uint32_t formatChannels;
@property (nonatomic, assign) double formatRate;
@property (nonatomic, assign) BOOL everAttached;
@property (nonatomic, assign) BOOL connected;
@property (nonatomic, assign) BOOL looping;
@property (nonatomic, assign) uint32_t generation;
@property (nonatomic, strong) NSMutableArray<AVAudioPCMBuffer *> *roundBuffers;
@end

@interface TmnfAudioBackend : NSObject
@property (nonatomic, strong) AVAudioEngine *engine;
@property (nonatomic, strong) NSMutableDictionary<NSNumber *, TmnfBackendSource *> *sources;
@property (nonatomic, strong) NSRecursiveLock *lock;
@property (nonatomic, assign) BOOL running;

+ (instancetype)shared;
- (TmnfBackendSource *)sourceForId:(uint32_t)sid create:(BOOL)create;
- (AVAudioPCMBuffer *)bufferForClip:(const TmnfAudioClip *)clip;
- (BOOL)connectSource:(TmnfBackendSource *)src format:(AVAudioFormat *)format;
- (void)scheduleRoundForSource:(TmnfBackendSource *)src sourceId:(uint32_t)sid generation:(uint32_t)gen;
- (void)scheduleAppendedBuffer:(AVAudioPCMBuffer *)buffer sourceId:(uint32_t)sid generation:(uint32_t)gen;
@end

void tmnf_audio_backend_log(NSString *text);

#endif
