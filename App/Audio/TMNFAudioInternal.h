#ifndef TMNF_AUDIO_INTERNAL_H
#define TMNF_AUDIO_INTERNAL_H

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "TMNFAudio.h"
#include "TMNFAudioBackend.h"

#include <pthread.h>
#include <stdint.h>
#include <string.h>

#define TMNF_AUDIO_MAX_BUFFERS 256
#define TMNF_AUDIO_MAX_SOURCES 128
#define TMNF_AUDIO_MAX_QUEUE 64
#define TMNF_AUDIO_LOG_CAPACITY 16384

typedef struct TmnfAudioBuffer {
    int inUse;
    int deletePending;
    int attached;
    ALenum format;
    ALsizei freq;
    ALsizei size;
    uint8_t *data;
} TmnfAudioBuffer;

typedef struct TmnfAudioSource {
    int inUse;
    ALuint id;
    ALuint buffer;
    ALfloat gain;
    ALfloat minGain;
    ALfloat maxGain;
    ALfloat pitch;
    ALfloat pos[3];
    ALfloat vel[3];
    ALfloat dir[3];
    ALfloat refDist;
    ALfloat rolloff;
    ALfloat maxDist;
    ALfloat coneInner;
    ALfloat coneOuter;
    ALfloat coneOuterGain;
    int sourceRelative;
    int looping;
    ALint state;
    ALuint queue[TMNF_AUDIO_MAX_QUEUE];
    int queueCount;
    int queueHead;
    int processed;
    ALuint generation;
    double silentStart;
    double pausedRemaining;
    int silentPlayed;
} TmnfAudioSource;

typedef struct TmnfAudioListener {
    ALfloat gain;
    ALfloat pos[3];
    ALfloat vel[3];
    ALfloat forward[3];
    ALfloat up[3];
} TmnfAudioListener;

typedef struct TmnfAudioContext {
    ALCdevice *device;
    ALint frequency;
    int running;
} TmnfAudioContext;

typedef struct TmnfAudioState {
    pthread_mutex_t lock;
    TmnfAudioBuffer buffers[TMNF_AUDIO_MAX_BUFFERS];
    TmnfAudioSource sources[TMNF_AUDIO_MAX_SOURCES];
    TmnfAudioListener listener;
    ALCdevice device;
    TmnfAudioContext context;
    ALCcontext *currentContext;
    ALenum alError;
    ALCenum alcError;
    ALenum distanceModel;
    ALfloat dopplerFactor;
    ALfloat dopplerVelocity;
    ALfloat speedOfSound;
    char log[TMNF_AUDIO_LOG_CAPACITY];
    size_t logLength;
    int win32Log;
    int deviceOpen;
    int initialized;
} TmnfAudioState;

extern TmnfAudioState g_audio;

/* State, locks, log, errors */
void tmnf_audio_lock(void);
void tmnf_audio_unlock(void);
void tmnf_audio_logf(const char *fmt, ...);
void tmnf_audio_set_al_error(ALenum err);
void tmnf_audio_set_alc_error(ALCenum err);
double tmnf_audio_now(void);

/* Objects */
TmnfAudioBuffer *tmnf_audio_find_buffer(ALuint id);
TmnfAudioSource *tmnf_audio_find_source(ALuint id);
TmnfAudioBuffer *tmnf_audio_alloc_buffer(ALuint *outId);
TmnfAudioSource *tmnf_audio_alloc_source(ALuint *outId);
int tmnf_audio_format_channels(ALenum format);
int tmnf_audio_format_bytes(ALenum format);
const char *tmnf_audio_format_name(ALenum format);
ALsizei tmnf_audio_buffer_frames(const TmnfAudioBuffer *b);
double tmnf_audio_buffer_duration(const TmnfAudioBuffer *b, ALfloat pitch);

/* Buffer / source operations */
void tmnf_audio_impl_delete_buffer(ALuint id);
void tmnf_audio_impl_set_buffer_data(TmnfAudioBuffer *b, ALenum format, const void *data,
                                     ALsizei size, ALsizei freq);
void tmnf_audio_set_source_buffer(TmnfAudioSource *s, ALuint buffer);
void tmnf_audio_queue_clear(TmnfAudioSource *s);
void tmnf_audio_impl_queue_buffers(TmnfAudioSource *s, ALsizei n, const ALuint *buffers);
ALuint tmnf_audio_impl_unqueue_buffer(TmnfAudioSource *s);
void tmnf_audio_destroy_source(TmnfAudioSource *s);
void tmnf_audio_push_source(TmnfAudioSource *s);
void tmnf_audio_push_all_sources(void);
void tmnf_audio_mark_stopped(TmnfAudioSource *s, const char *reason);
void tmnf_audio_refresh_state(TmnfAudioSource *s);
void tmnf_audio_impl_play(TmnfAudioSource *s);
void tmnf_audio_impl_stop(TmnfAudioSource *s, int fromBackend);
void tmnf_audio_impl_pause(TmnfAudioSource *s);
void tmnf_audio_channel_gain(const TmnfAudioSource *s, float *pan, float *attenuation);

#endif
