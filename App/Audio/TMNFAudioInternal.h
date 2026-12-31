#ifndef TMNF_AUDIO_INTERNAL_H
#define TMNF_AUDIO_INTERNAL_H

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "TMNFAudio.h"
#include "TMNFAudioBackend.h"

#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define TMNF_AUDIO_MAX_BUFFERS 2048
#define TMNF_AUDIO_MAX_SOURCES 1024
/* Reported to the game as ALC_MONO_SOURCES/ALC_STEREO_SOURCES; their sum stays
 * below the source pool so the game's own source allocation fits with room. */
#define TMNF_AUDIO_ALC_MONO_SOURCES 512
#define TMNF_AUDIO_ALC_STEREO_SOURCES 32
#define TMNF_AUDIO_LOG_CAP 16384

struct TmnfAudioDevice {
    int open;
};

struct TmnfAudioContext {
    int created;
    int frequency;
};

typedef struct {
    int inUse;
    ALuint id;
    ALenum format;
    ALsizei freq;
    uint8_t *data;
    size_t size;
    int attached;
    int deletePending;
    /* 0.16.74: basename of the sound file last read before alBufferData, for
     * the launcher/game log (which sound a source plays). */
    char name[96];
    /* 0.16.49: bumped on alBufferData so the backend's converted-buffer cache
     * never serves stale audio for a reused OpenAL buffer id. */
    uint32_t revision;
} TmnfAudioBuffer;

typedef struct {
    int inUse;
    ALuint id;
    ALenum state;
    ALuint buffer;      /* single buffer (alSourcei AL_BUFFER) */
    ALuint *queue;      /* queued buffer ids */
    int queueCount;
    int queueCap;
    int processed;      /* finished queued buffers */
    int looping;
    int sourceRelative;
    float gain;
    float pitch;
    float minGain;
    float maxGain;
    float refDist;
    float rolloff;
    float maxDist;
    float coneInner;
    float coneOuter;
    float coneOuterGain;
    float pos[3];
    float vel[3];
    float dir[3];
    uint32_t generation;   /* ignores stale backend completions */
    double silentStart;    /* start of the current playing segment (silent mode) */
    double silentPlayed;   /* seconds played before the current segment */
    /* 0.16.48: last values sent to the Objective-C backend, so unchanged
     * source/listener updates do not cross into AVAudioEngine every call. */
    float backendVolume;
    float backendPitch;
    float backendPan;
    int backendPushed;
    /* 0.16.76: set once a non-zero AL_POSITION has been logged for the source. */
    uint8_t posLogged;
} TmnfAudioSource;

typedef struct {
    ALuint id;
    int slot;
} TmnfAudioLookup;

typedef struct {
    float gain;
    float pos[3];
    float vel[3];
    float forward[3];
    float up[3];
} TmnfAudioListener;

typedef struct {
    pthread_mutex_t lock;
    struct TmnfAudioDevice device;
    struct TmnfAudioContext context;
    ALCcontext *currentContext;
    TmnfAudioBuffer buffers[TMNF_AUDIO_MAX_BUFFERS];
    TmnfAudioSource sources[TMNF_AUDIO_MAX_SOURCES];
    /* 0.16.48: direct-mapped id -> slot cache in front of the linear scan
     * (the game polls AL_SOURCE_STATE/BUFFERS_PROCESSED and updates sources
     * many times per frame). Entries are validated against the slot. */
    TmnfAudioLookup bufferLookup[256];
    TmnfAudioLookup sourceLookup[256];
    ALuint nextBufferId;
    ALuint nextSourceId;
    ALenum alError;
    ALCenum alcError;
    ALenum distanceModel;
    float dopplerFactor;
    TmnfAudioListener listener;
    int win32Log;
    int engineRunning;
    int sourceLogEvents;
    char log[TMNF_AUDIO_LOG_CAP];
    size_t logLen;
} TmnfAudioState;

extern TmnfAudioState g_audio;

void tmnf_audio_lock(void);
void tmnf_audio_unlock(void);
void tmnf_audio_logf(const char *fmt, ...);
void tmnf_audio_set_al_error(ALenum err);
void tmnf_audio_set_alc_error(ALCenum err);
double tmnf_audio_now(void);

TmnfAudioBuffer *tmnf_audio_find_buffer(ALuint id);
TmnfAudioSource *tmnf_audio_find_source(ALuint id);
TmnfAudioBuffer *tmnf_audio_alloc_buffer(ALuint *outId);
TmnfAudioSource *tmnf_audio_alloc_source(ALuint *outId);
void tmnf_audio_destroy_source(TmnfAudioSource *s);

const char *tmnf_audio_format_name(ALenum format);
size_t tmnf_audio_frame_bytes(ALenum format);
double tmnf_audio_buffer_duration(const TmnfAudioBuffer *b);
double tmnf_audio_source_duration(const TmnfAudioSource *s);

void tmnf_audio_push_source(TmnfAudioSource *s);
void tmnf_audio_push_all_sources(void);
/* 0.16.49: atomic counters read by the frame log (TMNFCore). */
void tmnf_audio_note_source_start(void);
void tmnf_audio_note_source_stop(void);
void tmnf_audio_impl_play(TmnfAudioSource *s);
void tmnf_audio_impl_stop(TmnfAudioSource *s, int releaseBuffers);
void tmnf_audio_impl_pause(TmnfAudioSource *s);
void tmnf_audio_impl_rewind(TmnfAudioSource *s);
void tmnf_audio_set_source_buffer(TmnfAudioSource *s, ALuint bufferId);
void tmnf_audio_queue_clear(TmnfAudioSource *s);
void tmnf_audio_mark_stopped(TmnfAudioSource *s, const char *why);
void tmnf_audio_refresh_state(TmnfAudioSource *s);
void tmnf_audio_impl_delete_buffer(ALuint id);
int tmnf_audio_impl_set_buffer_data(TmnfAudioBuffer *b, ALenum format, const void *data, ALsizei size, ALsizei freq);
void tmnf_audio_impl_queue_buffers(TmnfAudioSource *s, ALsizei n, const ALuint *buffers);
ALuint tmnf_audio_impl_unqueue_buffer(TmnfAudioSource *s);

#endif
