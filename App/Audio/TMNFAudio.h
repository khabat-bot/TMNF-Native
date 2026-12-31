#ifndef TMNF_AUDIO_H
#define TMNF_AUDIO_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* OpenAL 1.1 types (same sizes as the Windows headers). */
typedef char ALCboolean;
typedef char ALCchar;
typedef signed char ALCbyte;
typedef unsigned char ALCubyte;
typedef short ALCshort;
typedef int ALCint;
typedef unsigned int ALCuint;
typedef int ALCsizei;
typedef unsigned int ALCenum;
typedef float ALCfloat;
typedef double ALCdouble;
typedef char ALboolean;
typedef char ALchar;
typedef signed char ALbyte;
typedef unsigned char ALubyte;
typedef short ALshort;
typedef int ALint;
typedef unsigned int ALuint;
typedef int ALsizei;
typedef unsigned int ALenum;
typedef float ALfloat;
typedef double ALdouble;
typedef void ALCvoid;
typedef void ALvoid;

typedef struct TmnfAudioDevice ALCdevice;
typedef struct TmnfAudioContext ALCcontext;

/* ALC constants */
#define ALC_FALSE 0
#define ALC_TRUE 1
#define ALC_NO_ERROR 0
#define ALC_INVALID_DEVICE 0xA001
#define ALC_INVALID_CONTEXT 0xA002
#define ALC_INVALID_ENUM 0xA003
#define ALC_INVALID_VALUE 0xA004
#define ALC_OUT_OF_MEMORY 0xA005
#define ALC_MAJOR_VERSION 0x1000
#define ALC_MINOR_VERSION 0x1001
#define ALC_ATTRIBUTES_SIZE 0x1002
#define ALC_ALL_ATTRIBUTES 0x1003
#define ALC_DEFAULT_DEVICE_SPECIFIER 0x1004
#define ALC_DEVICE_SPECIFIER 0x1005
#define ALC_EXTENSIONS 0x1006
#define ALC_FREQUENCY 0x1007
#define ALC_REFRESH 0x1008
#define ALC_SYNC 0x1009
#define ALC_MONO_SOURCES 0x1010
#define ALC_STEREO_SOURCES 0x1011
#define ALC_CAPTURE_DEVICE_SPECIFIER 0x310
#define ALC_CAPTURE_DEFAULT_DEVICE_SPECIFIER 0x311
#define ALC_CAPTURE_SAMPLES 0x312

/* AL constants */
#define AL_FALSE 0
#define AL_TRUE 1
#define AL_NO_ERROR 0
#define AL_INVALID_NAME 0xA001
#define AL_INVALID_ENUM 0xA002
#define AL_INVALID_VALUE 0xA003
#define AL_INVALID_OPERATION 0xA004
#define AL_OUT_OF_MEMORY 0xA005

#define AL_FORMAT_MONO8 0x1100
#define AL_FORMAT_MONO16 0x1101
#define AL_FORMAT_STEREO8 0x1102
#define AL_FORMAT_STEREO16 0x1103

#define AL_FREQUENCY 0x2001
#define AL_BITS 0x2002
#define AL_CHANNELS 0x2003
#define AL_SIZE 0x2004

#define AL_SOURCE_RELATIVE 0x0202
#define AL_CONE_INNER_ANGLE 0x1001
#define AL_CONE_OUTER_ANGLE 0x1002
#define AL_PITCH 0x1003
#define AL_POSITION 0x1004
#define AL_DIRECTION 0x1005
#define AL_VELOCITY 0x1006
#define AL_LOOPING 0x1007
#define AL_BUFFER 0x1009
#define AL_GAIN 0x100A
#define AL_MIN_GAIN 0x100D
#define AL_MAX_GAIN 0x100E
#define AL_ORIENTATION 0x100F
#define AL_SOURCE_STATE 0x1010
#define AL_INITIAL 0x1011
#define AL_PLAYING 0x1012
#define AL_PAUSED 0x1013
#define AL_STOPPED 0x1014
#define AL_BUFFERS_QUEUED 0x1015
#define AL_BUFFERS_PROCESSED 0x1016
#define AL_REFERENCE_DISTANCE 0x1020
#define AL_ROLLOFF_FACTOR 0x1021
#define AL_CONE_OUTER_GAIN 0x1022
#define AL_MAX_DISTANCE 0x1023
#define AL_SEC_OFFSET 0x1024
#define AL_SAMPLE_OFFSET 0x1025
#define AL_BYTE_OFFSET 0x1026
#define AL_SOURCE_TYPE 0x1027
#define AL_STATIC 0x1028
#define AL_STREAMING 0x1029
#define AL_UNDETERMINED 0x1030

#define AL_VENDOR 0xB001
#define AL_VERSION 0xB002
#define AL_RENDERER 0xB003
#define AL_EXTENSIONS 0xB004

#define AL_DISTANCE_MODEL 0xD000
#define AL_NONE 0
#define AL_INVERSE_DISTANCE 0xD001
#define AL_INVERSE_DISTANCE_CLAMPED 0xD002
#define AL_LINEAR_DISTANCE 0xD003
#define AL_LINEAR_DISTANCE_CLAMPED 0xD004
#define AL_EXPONENT_DISTANCE 0xD005
#define AL_EXPONENT_DISTANCE_CLAMPED 0xD006

/* ---- ALC entry points ---- */
ALCdevice *alcOpenDevice(const ALCchar *devicename);
ALCboolean alcCloseDevice(ALCdevice *device);
ALCcontext *alcCreateContext(ALCdevice *device, const ALCint *attrlist);
ALCboolean alcMakeContextCurrent(ALCcontext *context);
void alcDestroyContext(ALCcontext *context);
void alcProcessContext(ALCcontext *context);
void alcSuspendContext(ALCcontext *context);
ALCenum alcGetError(ALCdevice *device);
const ALCchar *alcGetString(ALCdevice *device, ALCenum param);
void alcGetIntegerv(ALCdevice *device, ALCenum param, ALCsizei size, ALCint *values);
ALCboolean alcIsExtensionPresent(ALCdevice *device, const ALCchar *extname);
void *alcGetProcAddress(ALCdevice *device, const ALCchar *funcname);
ALCcontext *alcGetCurrentContext(void);
ALCdevice *alcGetContextsDevice(ALCcontext *context);

/* Capture: harmless stubs. alcCaptureOpenDevice returns NULL (no capture). */
ALCdevice *alcCaptureOpenDevice(const ALCchar *devicename, ALCuint frequency,
                                ALCenum format, ALCsizei buffersize);
ALCboolean alcCaptureCloseDevice(ALCdevice *device);
void alcCaptureStart(ALCdevice *device);
void alcCaptureStop(ALCdevice *device);
void alcCaptureSamples(ALCdevice *device, ALCvoid *buffer, ALCsizei samples);

/* ---- AL entry points ---- */
ALenum alGetError(void);
const ALchar *alGetString(ALenum param);
ALboolean alIsExtensionPresent(const ALchar *extname);
void *alGetProcAddress(const ALchar *funcname);
ALenum alGetEnumValue(const ALchar *ename);
void alDistanceModel(ALenum distanceModel);
void alDopplerFactor(ALfloat value);
void alDopplerVelocity(ALfloat value);
void alSpeedOfSound(ALfloat value);
void alEnable(ALenum capability);
void alDisable(ALenum capability);
ALboolean alIsEnabled(ALenum capability);
ALint alGetInteger(ALenum param);

void alGenSources(ALsizei n, ALuint *sources);
void alDeleteSources(ALsizei n, const ALuint *sources);
void alGenBuffers(ALsizei n, ALuint *buffers);
void alDeleteBuffers(ALsizei n, const ALuint *buffers);
void alBufferData(ALuint buffer, ALenum format, const void *data, ALsizei size, ALsizei freq);

void alSourcei(ALuint source, ALenum param, ALint value);
void alSourcef(ALuint source, ALenum param, ALfloat value);
void alSource3f(ALuint source, ALenum param, ALfloat value1, ALfloat value2, ALfloat value3);
void alSource3i(ALuint source, ALenum param, ALint value1, ALint value2, ALint value3);
void alSourcefv(ALuint source, ALenum param, const ALfloat *values);
void alSourceiv(ALuint source, ALenum param, const ALint *values);

void alSourcePlay(ALuint source);
void alSourceStop(ALuint source);
void alSourcePause(ALuint source);
void alSourceRewind(ALuint source);
void alSourcePlayv(ALsizei n, const ALuint *sources);
void alSourceStopv(ALsizei n, const ALuint *sources);
void alSourcePausev(ALsizei n, const ALuint *sources);
void alSourceRewindv(ALsizei n, const ALuint *sources);

void alSourceQueueBuffers(ALuint source, ALsizei n, const ALuint *buffers);
void alSourceUnqueueBuffers(ALuint source, ALsizei n, ALuint *buffers);

void alGetSourcei(ALuint source, ALenum param, ALint *value);
void alGetSourceiv(ALuint source, ALenum param, ALint *values);
void alGetSourcef(ALuint source, ALenum param, ALfloat *value);
void alGetSourcefv(ALuint source, ALenum param, ALfloat *values);
ALboolean alIsSource(ALuint name);
ALboolean alIsBuffer(ALuint name);
void alGetBufferi(ALuint buffer, ALenum param, ALint *value);
void alGetBufferiv(ALuint buffer, ALenum param, ALint *values);

void alListenerf(ALenum param, ALfloat value);
void alListener3f(ALenum param, ALfloat value1, ALfloat value2, ALfloat value3);
void alListenerfv(ALenum param, const ALfloat *values);
void alListeneri(ALenum param, ALint value);
void alListener3i(ALenum param, ALint value1, ALint value2, ALint value3);
void alListeneriv(ALenum param, const ALint *values);

/* ---- Native control and self test ---- */

typedef struct TmnfAudioSelfTestResult {
    int passed;
    ALuint buffer_id;
    ALuint source_id;
    ALuint sample_count;
    ALuint sample_rate;
    ALenum format;
    double duration_seconds;
    int engine_running;
    int output_setup;
    int output_running;
    double output_rate;
    unsigned output_channels;
    int alc_ok;
    int alloc_ok;
    char summary[256];
} TmnfAudioSelfTestResult;

/* Generates a short 440 Hz tone, stores it in a buffer, plays it on a
 * source and logs the result. Runs without the game. Returns a static
 * result valid until the next call. */
const TmnfAudioSelfTestResult *tmnf_audio_self_test_run(void);

/* 0.16.42: checks that a queued stream only stops when its last queued buffer
 * has finished, not when a backend completion arrives with buffers still
 * queued. Returns 1 on pass and writes a one-line log. */
int tmnf_audio_queue_finish_self_test(char *log, size_t log_cap);

/* 0.16.76: logs one [audio] mix line with the main mixer peak/RMS/clip count
 * and the loudest playing sources (requested and applied gain/pitch, loop,
 * queue count, position). Called from the 60-frame game log. */
void tmnf_audio_log_mix_snapshot(void);

/* 0.16.73: checks that non-finite AL_GAIN/AL_PITCH/AL_POSITION values are
 * ignored and that AL_LOOPING can be toggled on a playing source. Returns 1
 * on pass and writes a one-line log. */
int tmnf_audio_source_param_self_test(char *log, size_t log_cap);

/* 0.16.75: a source stopped and immediately played again in the same frame
 * must keep the new sound's gain and pitch instead of falling back to full
 * volume. Returns 1 on pass and writes a one-line log. */
int tmnf_audio_retrigger_param_self_test(char *log, size_t log_cap);

/* 0.16.74: names an OpenAL buffer after the sound file it came from so the
 * source start log lines say which sound is playing. */
void tmnf_audio_set_buffer_name(ALuint buffer, const char *name);

/* Audio log buffer (engine start/stop, source start/stop, errors). */
const char *tmnf_audio_last_log(void);
void tmnf_audio_clear_log(void);
void tmnf_audio_log_line(const char *line);

/* 1 = also send log lines to tmnf_win32_log_line (existing app log). */
void tmnf_audio_set_win32_log(int enabled);

int tmnf_audio_engine_running(void);

/* 0.16.49: cumulative diagnostics for the frame log: source starts/stops,
 * backend source connects (new node or format change) and engine restarts. */
void tmnf_audio_get_diag(uint64_t *source_starts, uint64_t *source_stops,
                         uint32_t *backend_connects, uint32_t *engine_restarts);

/* Stops the engine and releases every source. Safe to call at any time. */
void tmnf_audio_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif
