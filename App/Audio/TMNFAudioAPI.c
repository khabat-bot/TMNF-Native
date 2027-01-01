#include "TMNFAudioInternal.h"

/* 0.16.73: the game can pass NaN/infinite floats for a source that has not
 * been positioned yet; keep them out of the attenuation math and the
 * AVAudioPlayerNode parameters (fminf/fmaxf turn NaN into full volume). */
static int audio_finite(float value) {
    return isfinite(value) ? 1 : 0;
}

/* MARK: Buffers */

void alGenBuffers(ALsizei n, ALuint *buffers) {
    if (n <= 0) return;
    if (!buffers) {
        tmnf_audio_set_al_error(AL_INVALID_VALUE);
        return;
    }
    tmnf_audio_lock();
    int failed = 0;
    for (ALsizei i = 0; i < n; i++) {
        ALuint id = 0u;
        if (tmnf_audio_alloc_buffer(&id) == NULL) {
            failed = 1;
            buffers[i] = 0u;
        } else {
            buffers[i] = id;
        }
    }
    /* 0.16.9: one AL_OUT_OF_MEMORY per call (the old per-item error call
     * flooded the log and made a full pool look like hundreds of failures). */
    if (failed) tmnf_audio_set_al_error(AL_OUT_OF_MEMORY);
    tmnf_audio_unlock();
}

void alDeleteBuffers(ALsizei n, const ALuint *buffers) {
    if (n <= 0 || !buffers) return;
    tmnf_audio_lock();
    for (ALsizei i = 0; i < n; i++) {
        if (!tmnf_audio_find_buffer(buffers[i])) {
            tmnf_audio_set_al_error(AL_INVALID_NAME);
            continue;
        }
        tmnf_audio_impl_delete_buffer(buffers[i]);
    }
    tmnf_audio_unlock();
}

void alBufferData(ALuint buffer, ALenum format, const void *data, ALsizei size, ALsizei freq) {
    tmnf_audio_lock();
    TmnfAudioBuffer *b = tmnf_audio_find_buffer(buffer);
    if (!b) {
        tmnf_audio_set_al_error(AL_INVALID_NAME);
    } else {
        tmnf_audio_impl_set_buffer_data(b, format, data, size, freq);
    }
    tmnf_audio_unlock();
}

void tmnf_audio_set_buffer_name(ALuint buffer, const char *name) {
    if (!name || !name[0]) return;
    tmnf_audio_lock();
    TmnfAudioBuffer *b = tmnf_audio_find_buffer(buffer);
    if (b) {
        snprintf(b->name, sizeof(b->name), "%s", name);
    }
    tmnf_audio_unlock();
}

void alGetBufferi(ALuint buffer, ALenum param, ALint *value) {
    if (!value) {
        tmnf_audio_set_al_error(AL_INVALID_VALUE);
        return;
    }
    tmnf_audio_lock();
    TmnfAudioBuffer *b = tmnf_audio_find_buffer(buffer);
    if (!b) {
        tmnf_audio_set_al_error(AL_INVALID_NAME);
        tmnf_audio_unlock();
        return;
    }
    switch (param) {
        case AL_FREQUENCY: *value = (ALint)b->freq; break;
        case AL_BITS: *value = (b->format == AL_FORMAT_MONO16 || b->format == AL_FORMAT_STEREO16) ? 16 : 8; break;
        case AL_CHANNELS: *value = (b->format == AL_FORMAT_STEREO8 || b->format == AL_FORMAT_STEREO16) ? 2 : 1; break;
        case AL_SIZE: *value = (ALint)b->size; break;
        default: tmnf_audio_set_al_error(AL_INVALID_ENUM); break;
    }
    tmnf_audio_unlock();
}

void alGetBufferiv(ALuint buffer, ALenum param, ALint *values) {
    alGetBufferi(buffer, param, values);
}

ALboolean alIsBuffer(ALuint name) {
    return tmnf_audio_find_buffer(name) != NULL ? AL_TRUE : AL_FALSE;
}

ALboolean alIsSource(ALuint name) {
    return tmnf_audio_find_source(name) != NULL ? AL_TRUE : AL_FALSE;
}

/* MARK: Source generation */

void alGenSources(ALsizei n, ALuint *sources) {
    if (n <= 0) return;
    if (!sources) {
        tmnf_audio_set_al_error(AL_INVALID_VALUE);
        return;
    }
    tmnf_audio_lock();
    int failed = 0;
    for (ALsizei i = 0; i < n; i++) {
        ALuint id = 0u;
        if (tmnf_audio_alloc_source(&id) == NULL) {
            failed = 1;
            sources[i] = 0u;
        } else {
            sources[i] = id;
        }
    }
    if (failed) tmnf_audio_set_al_error(AL_OUT_OF_MEMORY);
    tmnf_audio_unlock();
}

void alDeleteSources(ALsizei n, const ALuint *sources) {
    if (n <= 0 || !sources) return;
    tmnf_audio_lock();
    for (ALsizei i = 0; i < n; i++) {
        TmnfAudioSource *s = tmnf_audio_find_source(sources[i]);
        if (!s) {
            tmnf_audio_set_al_error(AL_INVALID_NAME);
            continue;
        }
        tmnf_audio_destroy_source(s);
    }
    tmnf_audio_unlock();
}

/* MARK: Source attributes */

void alSourcei(ALuint source, ALenum param, ALint value) {
    tmnf_audio_lock();
    TmnfAudioSource *s = tmnf_audio_find_source(source);
    if (!s) {
        tmnf_audio_set_al_error(AL_INVALID_NAME);
        tmnf_audio_unlock();
        return;
    }
    switch (param) {
        case AL_BUFFER:
            tmnf_audio_set_source_buffer(s, (ALuint)value);
            break;
        case AL_LOOPING: {
            int looping = value != 0 ? 1 : 0;
            if (s->looping != looping) {
                s->looping = looping;
                if ((s->state == AL_PLAYING || s->state == AL_PAUSED) && g_audio.engineRunning) {
                    tmnf_audio_backend_set_looping(s->id, looping);
                }
            }
            break;
        }
        case AL_SOURCE_RELATIVE: {
            int relative = value != 0 ? 1 : 0;
            if (s->sourceRelative != relative) {
                s->sourceRelative = relative;
                tmnf_audio_push_source(s);
            }
            break;
        }
        case AL_CONE_INNER_ANGLE:
            s->coneInner = (float)value;
            break;
        case AL_CONE_OUTER_ANGLE:
            s->coneOuter = (float)value;
            break;
        case AL_SAMPLE_OFFSET:
            break;
        default:
            tmnf_audio_set_al_error(AL_INVALID_ENUM);
            break;
    }
    tmnf_audio_unlock();
}

void alSourcef(ALuint source, ALenum param, ALfloat value) {
    tmnf_audio_lock();
    TmnfAudioSource *s = tmnf_audio_find_source(source);
    if (!s) {
        tmnf_audio_set_al_error(AL_INVALID_NAME);
        tmnf_audio_unlock();
        return;
    }
    int push = 0;
    if (!audio_finite(value)) {
        tmnf_audio_unlock();
        return;
    }
    switch (param) {
        case AL_GAIN:
            if (value < 0.0f) { tmnf_audio_set_al_error(AL_INVALID_VALUE); break; }
            if (s->gain != value) { s->gain = value; push = 1; }
            break;
        case AL_PITCH:
            if (value <= 0.0f) { tmnf_audio_set_al_error(AL_INVALID_VALUE); break; }
            if (s->pitch != value) { s->pitch = value; push = 1; }
            break;
        case AL_MIN_GAIN:
            if (s->minGain != value) { s->minGain = value; push = 1; }
            break;
        case AL_MAX_GAIN:
            if (s->maxGain != value) { s->maxGain = value; push = 1; }
            break;
        case AL_REFERENCE_DISTANCE:
            if (value < 0.0f) { tmnf_audio_set_al_error(AL_INVALID_VALUE); break; }
            if (s->refDist != value) { s->refDist = value; push = 1; }
            break;
        case AL_ROLLOFF_FACTOR:
            if (value < 0.0f) { tmnf_audio_set_al_error(AL_INVALID_VALUE); break; }
            if (s->rolloff != value) { s->rolloff = value; push = 1; }
            break;
        case AL_MAX_DISTANCE:
            if (s->maxDist != value) { s->maxDist = value; push = 1; }
            break;
        case AL_CONE_INNER_ANGLE:
            s->coneInner = value;
            break;
        case AL_CONE_OUTER_ANGLE:
            s->coneOuter = value;
            break;
        case AL_CONE_OUTER_GAIN:
            s->coneOuterGain = value;
            break;
        case AL_SEC_OFFSET:
            break;
        default:
            tmnf_audio_set_al_error(AL_INVALID_ENUM);
            break;
    }
    if (push) tmnf_audio_push_source(s);
    tmnf_audio_unlock();
}

void alSource3f(ALuint source, ALenum param, ALfloat value1, ALfloat value2, ALfloat value3) {
    tmnf_audio_lock();
    TmnfAudioSource *s = tmnf_audio_find_source(source);
    if (!s) {
        tmnf_audio_set_al_error(AL_INVALID_NAME);
        tmnf_audio_unlock();
        return;
    }
    switch (param) {
        case AL_POSITION:
            if (!audio_finite(value1) || !audio_finite(value2) || !audio_finite(value3)) break;
            if (s->pos[0] != value1 || s->pos[1] != value2 || s->pos[2] != value3) {
                s->pos[0] = value1; s->pos[1] = value2; s->pos[2] = value3;
                /* 0.16.76: log the first non-zero position per source so the
                 * log shows whether the game uses 3D placement and what the
                 * attenuation/pan see. */
                if (!s->posLogged &&
                    (value1 != 0.0f || value2 != 0.0f || value3 != 0.0f)) {
                    static int pos_logs = 0;
                    s->posLogged = 1;
                    if (pos_logs < 64) {
                        pos_logs++;
                        tmnf_audio_logf("[audio] source %u pos=(%.2f,%.2f,%.2f) rel=%d\n",
                                        s->id, (double)value1, (double)value2, (double)value3,
                                        s->sourceRelative);
                    }
                }
                tmnf_audio_push_source(s);
            }
            break;
        case AL_VELOCITY:
            s->vel[0] = value1; s->vel[1] = value2; s->vel[2] = value3;
            break;
        case AL_DIRECTION:
            s->dir[0] = value1; s->dir[1] = value2; s->dir[2] = value3;
            break;
        default:
            tmnf_audio_set_al_error(AL_INVALID_ENUM);
            break;
    }
    tmnf_audio_unlock();
}

void alSource3i(ALuint source, ALenum param, ALint value1, ALint value2, ALint value3) {
    if (param == AL_SOURCE_RELATIVE) {
        alSourcei(source, AL_SOURCE_RELATIVE, value1);
        return;
    }
    alSource3f(source, param, (ALfloat)value1, (ALfloat)value2, (ALfloat)value3);
}

void alSourcefv(ALuint source, ALenum param, const ALfloat *values) {
    if (!values) {
        tmnf_audio_set_al_error(AL_INVALID_VALUE);
        return;
    }
    switch (param) {
        case AL_POSITION:
        case AL_VELOCITY:
        case AL_DIRECTION:
            alSource3f(source, param, values[0], values[1], values[2]);
            break;
        case AL_GAIN:
        case AL_PITCH:
        case AL_MIN_GAIN:
        case AL_MAX_GAIN:
        case AL_REFERENCE_DISTANCE:
        case AL_ROLLOFF_FACTOR:
        case AL_MAX_DISTANCE:
        case AL_CONE_INNER_ANGLE:
        case AL_CONE_OUTER_ANGLE:
        case AL_CONE_OUTER_GAIN:
        case AL_SEC_OFFSET:
            alSourcef(source, param, values[0]);
            break;
        default:
            tmnf_audio_set_al_error(AL_INVALID_ENUM);
            break;
    }
}

void alSourceiv(ALuint source, ALenum param, const ALint *values) {
    if (!values) {
        tmnf_audio_set_al_error(AL_INVALID_VALUE);
        return;
    }
    switch (param) {
        case AL_BUFFER:
        case AL_LOOPING:
        case AL_SOURCE_RELATIVE:
        case AL_CONE_INNER_ANGLE:
        case AL_CONE_OUTER_ANGLE:
            alSourcei(source, param, values[0]);
            break;
        case AL_POSITION:
        case AL_VELOCITY:
        case AL_DIRECTION:
            alSource3f(source, param, (ALfloat)values[0], (ALfloat)values[1], (ALfloat)values[2]);
            break;
        default:
            tmnf_audio_set_al_error(AL_INVALID_ENUM);
            break;
    }
}

/* MARK: Source transport */

static void with_source(ALuint source, void (*fn)(TmnfAudioSource *)) {
    tmnf_audio_lock();
    TmnfAudioSource *s = tmnf_audio_find_source(source);
    if (!s) {
        tmnf_audio_set_al_error(AL_INVALID_NAME);
    } else {
        fn(s);
    }
    tmnf_audio_unlock();
}

static void do_play(TmnfAudioSource *s) { tmnf_audio_impl_play(s); }
static void do_stop(TmnfAudioSource *s) { tmnf_audio_impl_stop(s, 0); }
static void do_pause(TmnfAudioSource *s) { tmnf_audio_impl_pause(s); }
static void do_rewind(TmnfAudioSource *s) { tmnf_audio_impl_rewind(s); }

void alSourcePlay(ALuint source) { with_source(source, do_play); }
void alSourceStop(ALuint source) { with_source(source, do_stop); }
void alSourcePause(ALuint source) { with_source(source, do_pause); }
void alSourceRewind(ALuint source) { with_source(source, do_rewind); }

void alSourcePlayv(ALsizei n, const ALuint *sources) {
    if (n <= 0 || !sources) return;
    for (ALsizei i = 0; i < n; i++) alSourcePlay(sources[i]);
}

void alSourceStopv(ALsizei n, const ALuint *sources) {
    if (n <= 0 || !sources) return;
    for (ALsizei i = 0; i < n; i++) alSourceStop(sources[i]);
}

void alSourcePausev(ALsizei n, const ALuint *sources) {
    if (n <= 0 || !sources) return;
    for (ALsizei i = 0; i < n; i++) alSourcePause(sources[i]);
}

void alSourceRewindv(ALsizei n, const ALuint *sources) {
    if (n <= 0 || !sources) return;
    for (ALsizei i = 0; i < n; i++) alSourceRewind(sources[i]);
}

void alSourceQueueBuffers(ALuint source, ALsizei n, const ALuint *buffers) {
    tmnf_audio_lock();
    TmnfAudioSource *s = tmnf_audio_find_source(source);
    if (!s) {
        tmnf_audio_set_al_error(AL_INVALID_NAME);
    } else if (n > 0 && buffers) {
        tmnf_audio_impl_queue_buffers(s, n, buffers);
    }
    tmnf_audio_unlock();
}

void alSourceUnqueueBuffers(ALuint source, ALsizei n, ALuint *buffers) {
    if (n <= 0) return;
    if (!buffers) {
        tmnf_audio_set_al_error(AL_INVALID_VALUE);
        return;
    }
    tmnf_audio_lock();
    TmnfAudioSource *s = tmnf_audio_find_source(source);
    if (!s) {
        tmnf_audio_set_al_error(AL_INVALID_NAME);
    } else {
        for (ALsizei i = 0; i < n; i++) {
            buffers[i] = tmnf_audio_impl_unqueue_buffer(s);
        }
    }
    tmnf_audio_unlock();
}

/* MARK: Source queries */

void alGetSourcei(ALuint source, ALenum param, ALint *value) {
    if (!value) {
        tmnf_audio_set_al_error(AL_INVALID_VALUE);
        return;
    }
    tmnf_audio_lock();
    TmnfAudioSource *s = tmnf_audio_find_source(source);
    if (!s) {
        tmnf_audio_set_al_error(AL_INVALID_NAME);
        tmnf_audio_unlock();
        return;
    }
    tmnf_audio_refresh_state(s);
    switch (param) {
        case AL_SOURCE_STATE: *value = (ALint)s->state; break;
        case AL_BUFFERS_QUEUED: *value = (ALint)s->queueCount; break;
        case AL_BUFFERS_PROCESSED: *value = (ALint)(s->processed < 0 ? 0 : s->processed); break;
        case AL_SOURCE_TYPE:
            *value = s->queueCount > 0 ? AL_STREAMING : (s->buffer != 0u ? AL_STATIC : AL_UNDETERMINED);
            break;
        case AL_BUFFER: *value = (ALint)s->buffer; break;
        case AL_LOOPING: *value = (ALint)s->looping; break;
        case AL_SOURCE_RELATIVE: *value = (ALint)s->sourceRelative; break;
        case AL_SEC_OFFSET:
        case AL_SAMPLE_OFFSET:
        case AL_BYTE_OFFSET:
            *value = 0;
            break;
        default:
            tmnf_audio_set_al_error(AL_INVALID_ENUM);
            break;
    }
    tmnf_audio_unlock();
}

void alGetSourceiv(ALuint source, ALenum param, ALint *values) {
    alGetSourcei(source, param, values);
}

void alGetSourcef(ALuint source, ALenum param, ALfloat *value) {
    if (!value) {
        tmnf_audio_set_al_error(AL_INVALID_VALUE);
        return;
    }
    tmnf_audio_lock();
    TmnfAudioSource *s = tmnf_audio_find_source(source);
    if (!s) {
        tmnf_audio_set_al_error(AL_INVALID_NAME);
        tmnf_audio_unlock();
        return;
    }
    tmnf_audio_refresh_state(s);
    switch (param) {
        case AL_GAIN: *value = s->gain; break;
        case AL_PITCH: *value = s->pitch; break;
        case AL_MIN_GAIN: *value = s->minGain; break;
        case AL_MAX_GAIN: *value = s->maxGain; break;
        case AL_REFERENCE_DISTANCE: *value = s->refDist; break;
        case AL_ROLLOFF_FACTOR: *value = s->rolloff; break;
        case AL_MAX_DISTANCE: *value = s->maxDist; break;
        case AL_CONE_INNER_ANGLE: *value = s->coneInner; break;
        case AL_CONE_OUTER_ANGLE: *value = s->coneOuter; break;
        case AL_CONE_OUTER_GAIN: *value = s->coneOuterGain; break;
        case AL_SEC_OFFSET: *value = 0.0f; break;
        default:
            tmnf_audio_set_al_error(AL_INVALID_ENUM);
            break;
    }
    tmnf_audio_unlock();
}

void alGetSourcefv(ALuint source, ALenum param, ALfloat *values) {
    alGetSourcef(source, param, values);
}

/* MARK: Listener */

void alListenerf(ALenum param, ALfloat value) {
    int refresh = 0;
    if (!audio_finite(value)) return;
    tmnf_audio_lock();
    switch (param) {
        case AL_GAIN:
            if (value < 0.0f) {
                tmnf_audio_set_al_error(AL_INVALID_VALUE);
            } else if (g_audio.listener.gain != value) {
                g_audio.listener.gain = value;
                refresh = 1;
            }
            break;
        default:
            tmnf_audio_set_al_error(AL_INVALID_ENUM);
            break;
    }
    tmnf_audio_unlock();
    if (refresh) tmnf_audio_push_all_sources();
}

void alListener3f(ALenum param, ALfloat value1, ALfloat value2, ALfloat value3) {
    int refresh = 0;
    if (!audio_finite(value1) || !audio_finite(value2) || !audio_finite(value3)) return;
    tmnf_audio_lock();
    switch (param) {
        case AL_POSITION:
            if (g_audio.listener.pos[0] != value1 ||
                g_audio.listener.pos[1] != value2 ||
                g_audio.listener.pos[2] != value3) {
                g_audio.listener.pos[0] = value1;
                g_audio.listener.pos[1] = value2;
                g_audio.listener.pos[2] = value3;
                refresh = 1;
            }
            break;
        case AL_VELOCITY:
            g_audio.listener.vel[0] = value1;
            g_audio.listener.vel[1] = value2;
            g_audio.listener.vel[2] = value3;
            break;
        default:
            tmnf_audio_set_al_error(AL_INVALID_ENUM);
            break;
    }
    tmnf_audio_unlock();
    if (refresh) tmnf_audio_push_all_sources();
}

void alListenerfv(ALenum param, const ALfloat *values) {
    if (!values) {
        tmnf_audio_set_al_error(AL_INVALID_VALUE);
        return;
    }
    switch (param) {
        case AL_POSITION:
        case AL_VELOCITY:
            alListener3f(param, values[0], values[1], values[2]);
            break;
        case AL_ORIENTATION:
            for (int i = 0; i < 6; i++) {
                if (!audio_finite(values[i])) return;
            }
            tmnf_audio_lock();
            for (int i = 0; i < 3; i++) g_audio.listener.forward[i] = values[i];
            for (int i = 0; i < 3; i++) g_audio.listener.up[i] = values[3 + i];
            tmnf_audio_unlock();
            break;
        case AL_GAIN:
            alListenerf(param, values[0]);
            break;
        default:
            tmnf_audio_set_al_error(AL_INVALID_ENUM);
            break;
    }
}

void alListeneri(ALenum param, ALint value) {
    alListenerf(param, (ALfloat)value);
}

void alListener3i(ALenum param, ALint value1, ALint value2, ALint value3) {
    alListener3f(param, (ALfloat)value1, (ALfloat)value2, (ALfloat)value3);
}

void alListeneriv(ALenum param, const ALint *values) {
    if (!values) {
        tmnf_audio_set_al_error(AL_INVALID_VALUE);
        return;
    }
    ALfloat f[6] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    switch (param) {
        case AL_POSITION:
        case AL_VELOCITY:
            f[0] = (ALfloat)values[0];
            f[1] = (ALfloat)values[1];
            f[2] = (ALfloat)values[2];
            alListenerfv(param, f);
            break;
        case AL_ORIENTATION:
            for (int i = 0; i < 6; i++) f[i] = (ALfloat)values[i];
            alListenerfv(param, f);
            break;
        case AL_GAIN:
            alListenerf(param, (ALfloat)values[0]);
            break;
        default:
            tmnf_audio_set_al_error(AL_INVALID_ENUM);
            break;
    }
}
