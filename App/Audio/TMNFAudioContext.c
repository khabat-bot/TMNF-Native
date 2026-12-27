#include "TMNFAudioInternal.h"
#include "../Core/TMNFWin32.h"

TmnfAudioState g_audio;

static pthread_once_t g_once = PTHREAD_ONCE_INIT;

static void audio_init_once(void) {
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_audio.lock, &attr);
    pthread_mutexattr_destroy(&attr);
    g_audio.nextBufferId = 1u;
    g_audio.nextSourceId = 1u;
    g_audio.distanceModel = AL_INVERSE_DISTANCE_CLAMPED;
    g_audio.dopplerFactor = 1.0f;
    g_audio.win32Log = 1;
    g_audio.listener.gain = 1.0f;
    g_audio.listener.forward[2] = -1.0f;
    g_audio.listener.up[1] = 1.0f;
    g_audio.context.frequency = 44100;
}

void tmnf_audio_lock(void) {
    pthread_once(&g_once, audio_init_once);
    pthread_mutex_lock(&g_audio.lock);
}

void tmnf_audio_unlock(void) {
    pthread_mutex_unlock(&g_audio.lock);
}

double tmnf_audio_now(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0.0;
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* MARK: Logging */

static void log_append_locked(const char *line, size_t n) {
    if (n + 2u >= TMNF_AUDIO_LOG_CAP) {
        n = TMNF_AUDIO_LOG_CAP - 3u;
    }
    if (g_audio.logLen + n + 2u >= TMNF_AUDIO_LOG_CAP) {
        size_t keep = g_audio.logLen / 2u;
        memmove(g_audio.log, g_audio.log + (g_audio.logLen - keep), keep);
        g_audio.logLen = keep;
    }
    memcpy(g_audio.log + g_audio.logLen, line, n);
    g_audio.logLen += n;
    g_audio.log[g_audio.logLen++] = '\n';
    g_audio.log[g_audio.logLen] = '\0';
}

static void log_emit(const char *text) {
    if (!text || !text[0]) return;
    char line[768];
    size_t n = strlen(text);
    while (n > 0 && (text[n - 1] == '\n' || text[n - 1] == '\r')) n--;
    if (n > sizeof(line) - 2u) n = sizeof(line) - 2u;
    if (n == 0) return;
    memcpy(line, text, n);
    line[n] = '\0';
    int forward = 0;
    tmnf_audio_lock();
    log_append_locked(line, n);
    forward = g_audio.win32Log;
    tmnf_audio_unlock();
    if (forward) {
        line[n++] = '\n';
        line[n] = '\0';
        tmnf_win32_log_line(line);
    }
}

void tmnf_audio_log_line(const char *line) {
    log_emit(line);
}

void tmnf_audio_logf(const char *fmt, ...) {
    char buf[700];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    log_emit(buf);
}

const char *tmnf_audio_last_log(void) {
    return g_audio.log;
}

void tmnf_audio_clear_log(void) {
    tmnf_audio_lock();
    g_audio.logLen = 0u;
    g_audio.log[0] = '\0';
    g_audio.sourceLogEvents = 0;
    tmnf_audio_unlock();
}

void tmnf_audio_set_win32_log(int enabled) {
    tmnf_audio_lock();
    g_audio.win32Log = enabled ? 1 : 0;
    tmnf_audio_unlock();
}

/* MARK: Errors */

static const char *al_error_name(ALenum e) {
    switch (e) {
        case AL_INVALID_NAME: return "AL_INVALID_NAME";
        case AL_INVALID_ENUM: return "AL_INVALID_ENUM";
        case AL_INVALID_VALUE: return "AL_INVALID_VALUE";
        case AL_INVALID_OPERATION: return "AL_INVALID_OPERATION";
        case AL_OUT_OF_MEMORY: return "AL_OUT_OF_MEMORY";
        default: return "AL_NO_ERROR";
    }
}

static const char *alc_error_name(ALCenum e) {
    switch (e) {
        case ALC_INVALID_DEVICE: return "ALC_INVALID_DEVICE";
        case ALC_INVALID_CONTEXT: return "ALC_INVALID_CONTEXT";
        case ALC_INVALID_ENUM: return "ALC_INVALID_ENUM";
        case ALC_INVALID_VALUE: return "ALC_INVALID_VALUE";
        case ALC_OUT_OF_MEMORY: return "ALC_OUT_OF_MEMORY";
        default: return "ALC_NO_ERROR";
    }
}

void tmnf_audio_set_al_error(ALenum err) {
    if (err == AL_NO_ERROR) return;
    /* Log only when no error is already pending: alGenSources/alGenBuffers on
     * a full pool no longer flood the phone log with identical lines. */
    if (g_audio.alError == AL_NO_ERROR) {
        g_audio.alError = err;
        tmnf_audio_logf("[audio] AL error 0x%04X (%s)\n", (unsigned)err, al_error_name(err));
    }
}

void tmnf_audio_set_alc_error(ALCenum err) {
    if (err == ALC_NO_ERROR) return;
    if (g_audio.alcError == ALC_NO_ERROR) {
        g_audio.alcError = err;
        tmnf_audio_logf("[audio] ALC error 0x%04X (%s)\n", (unsigned)err, alc_error_name(err));
    }
}

/* MARK: ALC */

int tmnf_audio_engine_running(void) {
    return g_audio.engineRunning;
}

/* 0.16.49: lock-free diagnostics counters for the 60-frame game log. */
static uint64_t g_diag_source_starts = 0u;
static uint64_t g_diag_source_stops = 0u;
static uint32_t g_diag_backend_connects = 0u;
static uint32_t g_diag_engine_restarts = 0u;

void tmnf_audio_note_source_start(void) {
    __atomic_fetch_add(&g_diag_source_starts, 1u, __ATOMIC_RELAXED);
}

void tmnf_audio_note_source_stop(void) {
    __atomic_fetch_add(&g_diag_source_stops, 1u, __ATOMIC_RELAXED);
}

void tmnf_audio_note_backend_connect(int restarted) {
    __atomic_fetch_add(&g_diag_backend_connects, 1u, __ATOMIC_RELAXED);
    if (restarted) __atomic_fetch_add(&g_diag_engine_restarts, 1u, __ATOMIC_RELAXED);
}

void tmnf_audio_note_backend_restart(void) {
    __atomic_fetch_add(&g_diag_engine_restarts, 1u, __ATOMIC_RELAXED);
}

void tmnf_audio_get_diag(uint64_t *source_starts, uint64_t *source_stops,
                         uint32_t *backend_connects, uint32_t *engine_restarts) {
    if (source_starts) *source_starts = __atomic_load_n(&g_diag_source_starts, __ATOMIC_RELAXED);
    if (source_stops) *source_stops = __atomic_load_n(&g_diag_source_stops, __ATOMIC_RELAXED);
    if (backend_connects) *backend_connects = __atomic_load_n(&g_diag_backend_connects, __ATOMIC_RELAXED);
    if (engine_restarts) *engine_restarts = __atomic_load_n(&g_diag_engine_restarts, __ATOMIC_RELAXED);
}

void tmnf_audio_shutdown(void) {
    tmnf_audio_lock();
    for (int i = 0; i < TMNF_AUDIO_MAX_SOURCES; i++) {
        TmnfAudioSource *s = &g_audio.sources[i];
        if (s->inUse && s->state != AL_STOPPED) {
            tmnf_audio_impl_stop(s, 0);
        }
    }
    int wasRunning = g_audio.engineRunning;
    g_audio.engineRunning = 0;
    tmnf_audio_unlock();
    if (wasRunning) {
        tmnf_audio_backend_shutdown();
    }
    tmnf_audio_logf("[audio] shutdown (engine_running=%d)\n", wasRunning);
}

ALCdevice *alcOpenDevice(const ALCchar *devicename) {
    tmnf_audio_lock();
    g_audio.device.open = 1;
    tmnf_audio_unlock();
    tmnf_audio_logf("[audio] alcOpenDevice(name=%s) -> device\n",
                    devicename ? devicename : "default");
    return &g_audio.device;
}

ALCboolean alcCloseDevice(ALCdevice *device) {
    if (device != &g_audio.device || !g_audio.device.open) {
        tmnf_audio_set_alc_error(ALC_INVALID_DEVICE);
        return ALC_FALSE;
    }
    tmnf_audio_lock();
    for (int i = 0; i < TMNF_AUDIO_MAX_SOURCES; i++) {
        TmnfAudioSource *s = &g_audio.sources[i];
        if (s->inUse && s->state != AL_STOPPED) {
            tmnf_audio_impl_stop(s, 0);
        }
    }
    if (g_audio.currentContext == &g_audio.context) g_audio.currentContext = NULL;
    g_audio.context.created = 0;
    int wasRunning = g_audio.engineRunning;
    g_audio.engineRunning = 0;
    g_audio.device.open = 0;
    tmnf_audio_unlock();
    if (wasRunning) {
        tmnf_audio_backend_shutdown();
    }
    tmnf_audio_logf("[audio] alcCloseDevice\n");
    return ALC_TRUE;
}

ALCcontext *alcCreateContext(ALCdevice *device, const ALCint *attrlist) {
    if (device != &g_audio.device || !g_audio.device.open) {
        tmnf_audio_set_alc_error(ALC_INVALID_DEVICE);
        return NULL;
    }
    ALCint frequency = 44100;
    ALCint refresh = 60;
    ALCint sync = 0;
    ALCint mono = 0;
    ALCint stereo = 0;
    if (attrlist) {
        for (int i = 0; attrlist[i] != 0; i += 2) {
            ALCint key = attrlist[i];
            ALCint val = attrlist[i + 1];
            switch (key) {
                case ALC_FREQUENCY: frequency = val; break;
                case ALC_REFRESH: refresh = val; break;
                case ALC_SYNC: sync = val; break;
                case ALC_MONO_SOURCES: mono = val; break;
                case ALC_STEREO_SOURCES: stereo = val; break;
                default: break;
            }
        }
    }
    tmnf_audio_lock();
    g_audio.context.created = 1;
    g_audio.context.frequency = frequency > 0 ? frequency : 44100;
    tmnf_audio_unlock();
    tmnf_audio_logf("[audio] alcCreateContext(frequency=%d, refresh=%d, sync=%d, mono=%d, stereo=%d)\n",
                    (int)frequency, (int)refresh, (int)sync, (int)mono, (int)stereo);
    return &g_audio.context;
}

ALCboolean alcMakeContextCurrent(ALCcontext *context) {
    if (context == NULL) {
        tmnf_audio_lock();
        g_audio.currentContext = NULL;
        tmnf_audio_unlock();
        tmnf_audio_logf("[audio] alcMakeContextCurrent(NULL)\n");
        return ALC_TRUE;
    }
    if (context != &g_audio.context || !g_audio.context.created) {
        tmnf_audio_set_alc_error(ALC_INVALID_CONTEXT);
        return ALC_FALSE;
    }
    tmnf_audio_lock();
    g_audio.currentContext = context;
    int running = g_audio.engineRunning;
    tmnf_audio_unlock();
    if (!running) {
        int started = tmnf_audio_backend_start();
        tmnf_audio_lock();
        g_audio.engineRunning = started ? 1 : 0;
        tmnf_audio_unlock();
        if (started) {
            tmnf_audio_logf("[audio] engine started: backend=AVAudioEngine session=playback mixable rate=%d\n",
                            (int)g_audio.context.frequency);
        } else {
            tmnf_audio_logf("[audio] engine not started (silent mode): the game runs without sound\n");
        }
    }
    tmnf_audio_lock();
    for (int i = 0; i < TMNF_AUDIO_MAX_SOURCES; i++) {
        if (g_audio.sources[i].inUse) g_audio.sources[i].backendPushed = 0;
    }
    tmnf_audio_unlock();
    tmnf_audio_push_all_sources();
    return ALC_TRUE;
}

void alcDestroyContext(ALCcontext *context) {
    if (context != &g_audio.context || !g_audio.context.created) {
        tmnf_audio_set_alc_error(ALC_INVALID_CONTEXT);
        return;
    }
    tmnf_audio_lock();
    for (int i = 0; i < TMNF_AUDIO_MAX_SOURCES; i++) {
        TmnfAudioSource *s = &g_audio.sources[i];
        if (s->inUse && s->state != AL_STOPPED) {
            tmnf_audio_impl_stop(s, 0);
        }
    }
    if (g_audio.currentContext == context) g_audio.currentContext = NULL;
    g_audio.context.created = 0;
    int wasRunning = g_audio.engineRunning;
    g_audio.engineRunning = 0;
    tmnf_audio_unlock();
    if (wasRunning) {
        tmnf_audio_backend_shutdown();
    }
    tmnf_audio_logf("[audio] alcDestroyContext\n");
}

void alcProcessContext(ALCcontext *context) {
    (void)context;
}

void alcSuspendContext(ALCcontext *context) {
    (void)context;
}

ALCenum alcGetError(ALCdevice *device) {
    (void)device;
    tmnf_audio_lock();
    ALCenum e = g_audio.alcError;
    g_audio.alcError = ALC_NO_ERROR;
    tmnf_audio_unlock();
    return e;
}

const ALCchar *alcGetString(ALCdevice *device, ALCenum param) {
    (void)device;
    switch (param) {
        case ALC_DEFAULT_DEVICE_SPECIFIER:
        case ALC_DEVICE_SPECIFIER:
            return "TMNF Native Audio";
        case ALC_EXTENSIONS:
            return "";
        case ALC_CAPTURE_DEFAULT_DEVICE_SPECIFIER:
        case ALC_CAPTURE_DEVICE_SPECIFIER:
            return "";
        default:
            break;
    }
    tmnf_audio_set_alc_error(ALC_INVALID_ENUM);
    return NULL;
}

void alcGetIntegerv(ALCdevice *device, ALCenum param, ALCsizei size, ALCint *values) {
    (void)device;
    if (size <= 0 || !values) {
        tmnf_audio_set_alc_error(ALC_INVALID_VALUE);
        return;
    }
    for (int i = 0; i < size; i++) values[i] = 0;
    switch (param) {
        case ALC_MAJOR_VERSION:
            values[0] = 1;
            break;
        case ALC_MINOR_VERSION:
            values[0] = 1;
            break;
        case ALC_ATTRIBUTES_SIZE:
            values[0] = 7;
            break;
        case ALC_FREQUENCY:
            values[0] = g_audio.context.frequency > 0 ? g_audio.context.frequency : 44100;
            break;
        case ALC_REFRESH:
            values[0] = 60;
            break;
        case ALC_SYNC:
            values[0] = 0;
            break;
        case ALC_MONO_SOURCES:
            values[0] = TMNF_AUDIO_ALC_MONO_SOURCES;
            break;
        case ALC_STEREO_SOURCES:
            values[0] = TMNF_AUDIO_ALC_STEREO_SOURCES;
            break;
        case ALC_CAPTURE_SAMPLES:
            values[0] = 0;
            break;
        case ALC_ALL_ATTRIBUTES:
            if (size >= 7) {
                values[0] = ALC_FREQUENCY;
                values[1] = g_audio.context.frequency;
                values[2] = ALC_REFRESH;
                values[3] = 60;
                values[4] = ALC_SYNC;
                values[5] = 0;
                values[6] = 0;
            }
            break;
        default:
            tmnf_audio_logf("[audio] alcGetIntegerv unknown param 0x%04X\n", (unsigned)param);
            tmnf_audio_set_alc_error(ALC_INVALID_ENUM);
            break;
    }
}

ALCboolean alcIsExtensionPresent(ALCdevice *device, const ALCchar *extname) {
    (void)device;
    (void)extname;
    return ALC_FALSE;
}

void *alcGetProcAddress(ALCdevice *device, const ALCchar *funcname) {
    (void)device;
    (void)funcname;
    return NULL;
}

ALCcontext *alcGetCurrentContext(void) {
    return g_audio.currentContext;
}

ALCdevice *alcGetContextsDevice(ALCcontext *context) {
    return context == &g_audio.context ? &g_audio.device : NULL;
}

/* MARK: Capture stubs */

ALCdevice *alcCaptureOpenDevice(const ALCchar *devicename, ALCuint frequency,
                                ALCenum format, ALCsizei buffersize) {
    (void)frequency;
    (void)format;
    (void)buffersize;
    tmnf_audio_logf("[audio] alcCaptureOpenDevice(name=%s) -> NULL (capture not supported)\n",
                    devicename ? devicename : "default");
    return NULL;
}

ALCboolean alcCaptureCloseDevice(ALCdevice *device) {
    (void)device;
    return ALC_TRUE;
}

void alcCaptureStart(ALCdevice *device) {
    (void)device;
}

void alcCaptureStop(ALCdevice *device) {
    (void)device;
}

void alcCaptureSamples(ALCdevice *device, ALCvoid *buffer, ALCsizei samples) {
    (void)device;
    (void)buffer;
    (void)samples;
}

/* MARK: AL global state */

ALenum alGetError(void) {
    tmnf_audio_lock();
    ALenum e = g_audio.alError;
    g_audio.alError = AL_NO_ERROR;
    tmnf_audio_unlock();
    return e;
}

const ALchar *alGetString(ALenum param) {
    switch (param) {
        case AL_VENDOR:
            return "TMNF Native Audio";
        case AL_VERSION:
            return "1.1";
        case AL_RENDERER:
            return "AVAudioEngine";
        case AL_EXTENSIONS:
            return "";
        default:
            break;
    }
    tmnf_audio_set_al_error(AL_INVALID_ENUM);
    return NULL;
}

ALboolean alIsExtensionPresent(const ALchar *extname) {
    (void)extname;
    return AL_FALSE;
}

void *alGetProcAddress(const ALchar *funcname) {
    (void)funcname;
    return NULL;
}

typedef struct {
    const char *name;
    ALenum value;
} TmnfAudioEnumEntry;

static const TmnfAudioEnumEntry g_enums[] = {
    {"AL_FORMAT_MONO8", AL_FORMAT_MONO8}, {"AL_FORMAT_MONO16", AL_FORMAT_MONO16},
    {"AL_FORMAT_STEREO8", AL_FORMAT_STEREO8}, {"AL_FORMAT_STEREO16", AL_FORMAT_STEREO16},
    {"AL_FREQUENCY", AL_FREQUENCY}, {"AL_BITS", AL_BITS}, {"AL_CHANNELS", AL_CHANNELS}, {"AL_SIZE", AL_SIZE},
    {"AL_SOURCE_RELATIVE", AL_SOURCE_RELATIVE}, {"AL_CONE_INNER_ANGLE", AL_CONE_INNER_ANGLE},
    {"AL_CONE_OUTER_ANGLE", AL_CONE_OUTER_ANGLE}, {"AL_PITCH", AL_PITCH}, {"AL_POSITION", AL_POSITION},
    {"AL_DIRECTION", AL_DIRECTION}, {"AL_VELOCITY", AL_VELOCITY}, {"AL_LOOPING", AL_LOOPING},
    {"AL_BUFFER", AL_BUFFER}, {"AL_GAIN", AL_GAIN}, {"AL_MIN_GAIN", AL_MIN_GAIN}, {"AL_MAX_GAIN", AL_MAX_GAIN},
    {"AL_ORIENTATION", AL_ORIENTATION}, {"AL_SOURCE_STATE", AL_SOURCE_STATE}, {"AL_INITIAL", AL_INITIAL},
    {"AL_PLAYING", AL_PLAYING}, {"AL_PAUSED", AL_PAUSED}, {"AL_STOPPED", AL_STOPPED},
    {"AL_BUFFERS_QUEUED", AL_BUFFERS_QUEUED}, {"AL_BUFFERS_PROCESSED", AL_BUFFERS_PROCESSED},
    {"AL_REFERENCE_DISTANCE", AL_REFERENCE_DISTANCE}, {"AL_ROLLOFF_FACTOR", AL_ROLLOFF_FACTOR},
    {"AL_CONE_OUTER_GAIN", AL_CONE_OUTER_GAIN}, {"AL_MAX_DISTANCE", AL_MAX_DISTANCE},
    {"AL_SEC_OFFSET", AL_SEC_OFFSET}, {"AL_SAMPLE_OFFSET", AL_SAMPLE_OFFSET}, {"AL_BYTE_OFFSET", AL_BYTE_OFFSET},
    {"AL_SOURCE_TYPE", AL_SOURCE_TYPE}, {"AL_STATIC", AL_STATIC}, {"AL_STREAMING", AL_STREAMING},
    {"AL_UNDETERMINED", AL_UNDETERMINED},
    {"AL_TRUE", AL_TRUE}, {"AL_FALSE", AL_FALSE},
    {"AL_NONE", AL_NONE}, {"AL_INVERSE_DISTANCE", AL_INVERSE_DISTANCE},
    {"AL_INVERSE_DISTANCE_CLAMPED", AL_INVERSE_DISTANCE_CLAMPED},
    {"AL_LINEAR_DISTANCE", AL_LINEAR_DISTANCE}, {"AL_LINEAR_DISTANCE_CLAMPED", AL_LINEAR_DISTANCE_CLAMPED},
    {"AL_EXPONENT_DISTANCE", AL_EXPONENT_DISTANCE},
    {"AL_EXPONENT_DISTANCE_CLAMPED", AL_EXPONENT_DISTANCE_CLAMPED},
    {"ALC_FALSE", ALC_FALSE}, {"ALC_TRUE", ALC_TRUE}, {"ALC_FREQUENCY", ALC_FREQUENCY},
    {"ALC_REFRESH", ALC_REFRESH}, {"ALC_SYNC", ALC_SYNC},
    {"ALC_MONO_SOURCES", ALC_MONO_SOURCES}, {"ALC_STEREO_SOURCES", ALC_STEREO_SOURCES},
    {"ALC_DEFAULT_DEVICE_SPECIFIER", ALC_DEFAULT_DEVICE_SPECIFIER},
    {"ALC_DEVICE_SPECIFIER", ALC_DEVICE_SPECIFIER}, {"ALC_EXTENSIONS", ALC_EXTENSIONS}
};

ALenum alGetEnumValue(const ALchar *ename) {
    if (!ename) return 0u;
    for (size_t i = 0; i < sizeof(g_enums) / sizeof(g_enums[0]); i++) {
        if (strcmp(g_enums[i].name, ename) == 0) return g_enums[i].value;
    }
    return 0u;
}

void alDistanceModel(ALenum distanceModel) {
    switch (distanceModel) {
        case AL_NONE:
        case AL_INVERSE_DISTANCE:
        case AL_INVERSE_DISTANCE_CLAMPED:
        case AL_LINEAR_DISTANCE:
        case AL_LINEAR_DISTANCE_CLAMPED:
        case AL_EXPONENT_DISTANCE:
        case AL_EXPONENT_DISTANCE_CLAMPED:
            break;
        default:
            tmnf_audio_set_al_error(AL_INVALID_VALUE);
            return;
    }
    tmnf_audio_lock();
    int changed = g_audio.distanceModel != distanceModel;
    if (changed) g_audio.distanceModel = distanceModel;
    tmnf_audio_unlock();
    if (changed) tmnf_audio_push_all_sources();
}

void alDopplerFactor(ALfloat value) {
    if (value < 0.0f) {
        tmnf_audio_set_al_error(AL_INVALID_VALUE);
        return;
    }
    tmnf_audio_lock();
    g_audio.dopplerFactor = value;
    tmnf_audio_unlock();
}

void alDopplerVelocity(ALfloat value) {
    (void)value;
}

void alSpeedOfSound(ALfloat value) {
    (void)value;
}

void alEnable(ALenum capability) {
    (void)capability;
    tmnf_audio_set_al_error(AL_INVALID_ENUM);
}

void alDisable(ALenum capability) {
    (void)capability;
    tmnf_audio_set_al_error(AL_INVALID_ENUM);
}

ALboolean alIsEnabled(ALenum capability) {
    (void)capability;
    return AL_FALSE;
}

ALint alGetInteger(ALenum param) {
    if (param == AL_DISTANCE_MODEL) return (ALint)g_audio.distanceModel;
    tmnf_audio_set_al_error(AL_INVALID_ENUM);
    return 0;
}
