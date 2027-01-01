#include "TMNFAudioInternal.h"

/* MARK: Tables */

/* 0.16.48: every OpenAL call resolves a buffer or source id; the game polls
 * state and updates positions many times per frame, and scanning 2048/1024
 * slots per lookup showed up in audio-heavy frames. The direct-mapped cache
 * avoids the scan for repeated ids and validates the slot before trusting it. */
#define TMNF_AUDIO_LOOKUP_MASK 255u
static inline uint32_t audio_lookup_hash(ALuint id) {
    return ((uint32_t)id * 2654435761u) >> 24;
}

/* 0.16.76: source start/stop/position lines are the main diagnostic for a
 * loud sound on the phone; keep the first 1200 events (400 was used up by
 * race-start sound setup alone, so stops were missing from the log). */
static int audio_source_log_allowed(void) {
    if (g_audio.sourceLogEvents >= 1200) return 0;
    g_audio.sourceLogEvents++;
    return 1;
}

TmnfAudioBuffer *tmnf_audio_find_buffer(ALuint id) {
    if (id == 0u) return NULL;
    uint32_t h = audio_lookup_hash(id);
    if (g_audio.bufferLookup[h].id == id) {
        int slot = g_audio.bufferLookup[h].slot;
        if (slot >= 0 && slot < TMNF_AUDIO_MAX_BUFFERS) {
            TmnfAudioBuffer *b = &g_audio.buffers[slot];
            if (b->inUse && b->id == id) return b;
        }
    }
    for (int i = 0; i < TMNF_AUDIO_MAX_BUFFERS; i++) {
        if (g_audio.buffers[i].inUse && g_audio.buffers[i].id == id) {
            g_audio.bufferLookup[h].slot = i;
            g_audio.bufferLookup[h].id = id;
            return &g_audio.buffers[i];
        }
    }
    return NULL;
}

TmnfAudioSource *tmnf_audio_find_source(ALuint id) {
    if (id == 0u) return NULL;
    uint32_t h = audio_lookup_hash(id);
    if (g_audio.sourceLookup[h].id == id) {
        int slot = g_audio.sourceLookup[h].slot;
        if (slot >= 0 && slot < TMNF_AUDIO_MAX_SOURCES) {
            TmnfAudioSource *s = &g_audio.sources[slot];
            if (s->inUse && s->id == id) return s;
        }
    }
    for (int i = 0; i < TMNF_AUDIO_MAX_SOURCES; i++) {
        if (g_audio.sources[i].inUse && g_audio.sources[i].id == id) {
            g_audio.sourceLookup[h].slot = i;
            g_audio.sourceLookup[h].id = id;
            return &g_audio.sources[i];
        }
    }
    return NULL;
}

TmnfAudioBuffer *tmnf_audio_alloc_buffer(ALuint *outId) {
    for (int i = 0; i < TMNF_AUDIO_MAX_BUFFERS; i++) {
        TmnfAudioBuffer *b = &g_audio.buffers[i];
        if (b->inUse) continue;
        memset(b, 0, sizeof(*b));
        ALuint id = g_audio.nextBufferId++;
        if (id == 0u) id = g_audio.nextBufferId++;
        while (tmnf_audio_find_buffer(id) != NULL) id = ++g_audio.nextBufferId;
        g_audio.nextBufferId = id + 1u;
        b->inUse = 1;
        b->id = id;
        {
            uint32_t h = audio_lookup_hash(id);
            g_audio.bufferLookup[h].slot = i;
            g_audio.bufferLookup[h].id = id;
        }
        if (outId) *outId = id;
        return b;
    }
    return NULL;
}

TmnfAudioSource *tmnf_audio_alloc_source(ALuint *outId) {
    for (int i = 0; i < TMNF_AUDIO_MAX_SOURCES; i++) {
        TmnfAudioSource *s = &g_audio.sources[i];
        if (s->inUse) continue;
        memset(s, 0, sizeof(*s));
        ALuint id = g_audio.nextSourceId++;
        if (id == 0u) id = g_audio.nextSourceId++;
        while (tmnf_audio_find_source(id) != NULL) id = ++g_audio.nextSourceId;
        g_audio.nextSourceId = id + 1u;
        s->inUse = 1;
        s->id = id;
        s->state = AL_INITIAL;
        s->gain = 1.0f;
        s->pitch = 1.0f;
        s->minGain = 0.0f;
        s->maxGain = 1.0f;
        s->refDist = 1.0f;
        s->rolloff = 1.0f;
        s->maxDist = 1.0e9f;
        s->coneInner = 360.0f;
        s->coneOuter = 360.0f;
        s->coneOuterGain = 0.0f;
        s->dir[2] = -1.0f;
        {
            uint32_t h = audio_lookup_hash(id);
            g_audio.sourceLookup[h].slot = i;
            g_audio.sourceLookup[h].id = id;
        }
        if (outId) *outId = id;
        return s;
    }
    return NULL;
}

/* MARK: Format helpers */

size_t tmnf_audio_frame_bytes(ALenum format) {
    switch (format) {
        case AL_FORMAT_MONO8: return 1u;
        case AL_FORMAT_MONO16: return 2u;
        case AL_FORMAT_STEREO8: return 2u;
        case AL_FORMAT_STEREO16: return 4u;
        default: return 0u;
    }
}

const char *tmnf_audio_format_name(ALenum format) {
    switch (format) {
        case AL_FORMAT_MONO8: return "MONO8";
        case AL_FORMAT_MONO16: return "MONO16";
        case AL_FORMAT_STEREO8: return "STEREO8";
        case AL_FORMAT_STEREO16: return "STEREO16";
        default: return "UNKNOWN";
    }
}

double tmnf_audio_buffer_duration(const TmnfAudioBuffer *b) {
    if (!b || !b->data || b->freq <= 0) return 0.0;
    size_t frame = tmnf_audio_frame_bytes(b->format);
    if (frame == 0u) return 0.0;
    return (double)(b->size / frame) / (double)b->freq;
}

double tmnf_audio_source_duration(const TmnfAudioSource *s) {
    if (!s) return 0.0;
    if (s->queueCount > 0) {
        double total = 0.0;
        for (int i = 0; i < s->queueCount; i++) {
            total += tmnf_audio_buffer_duration(tmnf_audio_find_buffer(s->queue[i]));
        }
        return total;
    }
    if (s->buffer != 0u) return tmnf_audio_buffer_duration(tmnf_audio_find_buffer(s->buffer));
    return 0.0;
}

/* MARK: Buffers */

void tmnf_audio_impl_delete_buffer(ALuint id) {
    TmnfAudioBuffer *b = tmnf_audio_find_buffer(id);
    if (!b) return;
    if (b->attached > 0) {
        b->deletePending = 1;
        return;
    }
    free(b->data);
    memset(b, 0, sizeof(*b));
}

int tmnf_audio_impl_set_buffer_data(TmnfAudioBuffer *b, ALenum format, const void *data,
                                    ALsizei size, ALsizei freq) {
    if (!b) return 0;
    if (tmnf_audio_frame_bytes(format) == 0u) {
        tmnf_audio_set_al_error(AL_INVALID_ENUM);
        return 0;
    }
    if (!data || size <= 0 || freq < 4000 || freq > 192000) {
        tmnf_audio_set_al_error(AL_INVALID_VALUE);
        return 0;
    }
    if ((size_t)size > 64u * 1024u * 1024u) {
        tmnf_audio_set_al_error(AL_INVALID_VALUE);
        return 0;
    }
    uint8_t *copy = (uint8_t *)malloc((size_t)size);
    if (!copy) {
        tmnf_audio_set_al_error(AL_OUT_OF_MEMORY);
        return 0;
    }
    memcpy(copy, data, (size_t)size);
    free(b->data);
    b->data = copy;
    b->size = (size_t)size;
    b->format = format;
    b->freq = freq;
    b->revision++;
    if (b->revision == 0u) b->revision = 1u;
    return 1;
}

static void buffer_release(ALuint id) {
    TmnfAudioBuffer *b = tmnf_audio_find_buffer(id);
    if (!b) return;
    if (b->attached > 0) b->attached--;
    if (b->attached == 0 && b->deletePending) {
        free(b->data);
        memset(b, 0, sizeof(*b));
    }
}

void tmnf_audio_destroy_source(TmnfAudioSource *s) {
    if (!s || !s->inUse) return;
    s->generation++;
    tmnf_audio_backend_destroy_source(s->id);
    if (s->buffer != 0u) {
        ALuint previous = s->buffer;
        s->buffer = 0u;
        buffer_release(previous);
    }
    tmnf_audio_queue_clear(s);
    memset(s, 0, sizeof(*s));
}

/* MARK: Attenuation and source parameters */

static float clampf(float v, float lo, float hi) {
    if (!(v >= lo)) return lo;
    if (v > hi) return hi;
    return v;
}

void tmnf_audio_push_source(TmnfAudioSource *s) {
    if (!s || !s->inUse) return;
    /* 0.16.48: only playing sources need backend parameters; stopped sources
     * pick up their values when they start, and every alListener* call used
     * to walk the whole 1024-slot source pool through the Objective-C layer. */
    if (s->state != AL_PLAYING || !g_audio.engineRunning) {
        s->backendPushed = 0;
        return;
    }
    float requested = s->gain * g_audio.listener.gain;
    if (!isfinite(requested)) requested = 0.0f;
    if (requested < s->minGain) requested = s->minGain;
    if (requested > s->maxGain) requested = s->maxGain;
    float attenuation = 1.0f;
    float pan = 0.0f;
    if (!s->sourceRelative) {
        float dx = s->pos[0] - g_audio.listener.pos[0];
        float dy = s->pos[1] - g_audio.listener.pos[1];
        float dz = s->pos[2] - g_audio.listener.pos[2];
        float dist = sqrtf(dx * dx + dy * dy + dz * dz);
        if (!isfinite(dist)) dist = 1.0e9f;
        float ref = s->refDist > 0.001f ? s->refDist : 0.001f;
        float roll = s->rolloff > 0.0f ? s->rolloff : 0.0f;
        float maxd = s->maxDist > ref ? s->maxDist : ref * 1000.0f;
        switch (g_audio.distanceModel) {
            case AL_NONE:
                attenuation = 1.0f;
                break;
            case AL_LINEAR_DISTANCE:
            case AL_LINEAR_DISTANCE_CLAMPED: {
                float d = clampf(dist, ref, maxd);
                attenuation = 1.0f - roll * (d - ref) / (maxd - ref);
                break;
            }
            case AL_EXPONENT_DISTANCE:
            case AL_EXPONENT_DISTANCE_CLAMPED: {
                float d = dist > ref ? dist : ref;
                if (g_audio.distanceModel == AL_EXPONENT_DISTANCE_CLAMPED && d > maxd) d = maxd;
                attenuation = dist <= ref ? 1.0f : powf(d / ref, -roll);
                break;
            }
            default: {
                float d = dist > ref ? dist : ref;
                if (g_audio.distanceModel == AL_INVERSE_DISTANCE_CLAMPED && d > maxd) d = maxd;
                attenuation = ref / (ref + roll * (d - ref));
                break;
            }
        }
        if (!isfinite(attenuation)) attenuation = 0.0f;
        attenuation = clampf(attenuation, 0.0f, 1.0f);
        pan = (s->pos[0] - g_audio.listener.pos[0]) / (ref * 4.0f);
        if (!isfinite(pan)) pan = 0.0f;
        pan = clampf(pan, -1.0f, 1.0f);
    }
    float volume = requested * attenuation;
    if (!isfinite(volume)) volume = 0.0f;
    volume = clampf(volume, 0.0f, 1.0f);
    float pitch = isfinite(s->pitch) ? s->pitch : 1.0f;
    pitch = clampf(pitch, 0.25f, 4.0f);
    if (s->backendPushed && s->backendVolume == volume &&
        s->backendPitch == pitch && s->backendPan == pan) {
        return;
    }
    s->backendVolume = volume;
    s->backendPitch = pitch;
    s->backendPan = pan;
    s->backendPushed = 1;
    tmnf_audio_backend_update_source(s->id, volume, pitch, pan);
}

void tmnf_audio_push_all_sources(void) {
    for (int i = 0; i < TMNF_AUDIO_MAX_SOURCES; i++) {
        TmnfAudioSource *s = &g_audio.sources[i];
        if (s->inUse && s->state == AL_PLAYING) tmnf_audio_push_source(s);
    }
}

/* 0.16.76: one line per 60-frame report with the main mixer output level and
 * the loudest playing sources (what the game asked for next to what the
 * backend actually has, plus loop/queue/position). When the output clips or
 * comes close to full scale the line is written every report instead of every
 * other one. */
void tmnf_audio_log_mix_snapshot(void) {
    if (!g_audio.engineRunning) return;
    float peak = 0.0f, rms = 0.0f;
    uint32_t clipped = 0u;
    tmnf_audio_backend_take_level(&peak, &rms, &clipped);
    /* The meter is reset on every read; keep the loudest values until the
     * snapshot is actually written so skipped reports lose nothing. */
    static float acc_peak = 0.0f, acc_rms = 0.0f;
    static uint32_t acc_clipped = 0u;
    if (peak > acc_peak) acc_peak = peak;
    if (rms > acc_rms) acc_rms = rms;
    if (clipped > 0u) acc_clipped += clipped;
    enum { TMNF_MIX_TOP = 4 };
    typedef struct {
        ALuint id;
        float gain;
        float pitch;
        float volume;
        float rate;
        float px;
        float py;
        float pz;
        int looping;
        int relative;
        int queued;
        char name[40];
    } TmnfMixEntry;
    TmnfMixEntry top[TMNF_MIX_TOP];
    int topCount = 0;
    int playing = 0;
    tmnf_audio_lock();
    for (int i = 0; i < TMNF_AUDIO_MAX_SOURCES; i++) {
        TmnfAudioSource *s = &g_audio.sources[i];
        if (!s->inUse || s->state != AL_PLAYING) continue;
        playing++;
        float vol = s->backendPushed ? s->backendVolume : 0.0f;
        if (vol < 0.02f) continue;
        TmnfMixEntry e;
        memset(&e, 0, sizeof(e));
        e.id = s->id;
        e.gain = s->gain;
        e.pitch = s->pitch;
        e.volume = vol;
        e.rate = s->backendPitch;
        e.px = s->pos[0];
        e.py = s->pos[1];
        e.pz = s->pos[2];
        e.looping = s->looping;
        e.relative = s->sourceRelative;
        e.queued = s->queueCount;
        TmnfAudioBuffer *b = NULL;
        if (s->buffer != 0u) b = tmnf_audio_find_buffer(s->buffer);
        else if (s->queueCount > 0) b = tmnf_audio_find_buffer(s->queue[0]);
        const char *nm = (b && b->name[0]) ? b->name : "-";
        size_t k = 0u;
        for (; nm[k] && k + 1u < sizeof(e.name); k++) {
            char ch = nm[k];
            e.name[k] = (ch == ' ' || ch == '[' || ch == ']') ? '_' : ch;
        }
        e.name[k] = '\0';
        int pos = topCount;
        while (pos > 0 && top[pos - 1].volume < e.volume) pos--;
        int last = topCount < TMNF_MIX_TOP ? topCount : TMNF_MIX_TOP - 1;
        if (pos < TMNF_MIX_TOP) {
            for (int j = last; j > pos; j--) top[j] = top[j - 1];
            top[pos] = e;
            if (topCount < TMNF_MIX_TOP) topCount++;
        }
    }
    tmnf_audio_unlock();
    if (playing == 0 && acc_clipped == 0u && acc_peak < 0.01f) return;
    static int mix_snapshot_ticks = 0;
    mix_snapshot_ticks++;
    if (acc_clipped == 0u && acc_peak < 0.9f && (mix_snapshot_ticks & 1) != 0) return;
    peak = acc_peak;
    rms = acc_rms;
    clipped = acc_clipped;
    acc_peak = 0.0f;
    acc_rms = 0.0f;
    acc_clipped = 0u;
    char line[700];
    int n = snprintf(line, sizeof(line), "[audio] mix peak=%.2f rms=%.2f clip=%u play=%d",
                     (double)peak, (double)rms, (unsigned)clipped, playing);
    if (n < 0) n = 0;
    for (int i = 0; i < topCount && n < (int)sizeof(line) - 160; i++) {
        int wrote = snprintf(line + n, sizeof(line) - (size_t)n,
                             " [s%u %s g=%.2f p=%.2f v=%.2f r=%.2f l=%d q=%d%s",
                             (unsigned)top[i].id, top[i].name,
                             (double)top[i].gain, (double)top[i].pitch,
                             (double)top[i].volume, (double)top[i].rate,
                             top[i].looping, top[i].queued,
                             top[i].relative ? " rel" : "");
        if (wrote < 0) break;
        n += wrote;
        if (n >= (int)sizeof(line)) { n = (int)sizeof(line) - 1; break; }
        if (top[i].px != 0.0f || top[i].py != 0.0f || top[i].pz != 0.0f) {
            wrote = snprintf(line + n, sizeof(line) - (size_t)n, " x=%.1f,%.1f,%.1f]",
                             (double)top[i].px, (double)top[i].py, (double)top[i].pz);
        } else {
            wrote = snprintf(line + n, sizeof(line) - (size_t)n, "]");
        }
        if (wrote < 0) break;
        n += wrote;
        if (n >= (int)sizeof(line)) { n = (int)sizeof(line) - 1; break; }
    }
    line[n] = '\0';
    tmnf_audio_log_line(line);
}

/* MARK: Source state helpers */

void tmnf_audio_mark_stopped(TmnfAudioSource *s, const char *why) {
    if (!s || s->state == AL_STOPPED) return;
    int wasActive = (s->state == AL_PLAYING || s->state == AL_PAUSED);
    s->state = AL_STOPPED;
    s->generation++;
    s->silentPlayed = 0.0;
    s->silentStart = 0.0;
    tmnf_audio_note_source_stop();
    if (audio_source_log_allowed())
        tmnf_audio_logf("[audio] source %u stop (%s)\n", s->id, why ? why : "done");
    if (wasActive) tmnf_audio_backend_stop(s->id);
}

void tmnf_audio_refresh_state(TmnfAudioSource *s) {
    if (!s || s->state != AL_PLAYING) return;
    if (g_audio.engineRunning) return;
    if (s->looping) return;
    double duration = tmnf_audio_source_duration(s);
    if (duration <= 0.0) {
        tmnf_audio_mark_stopped(s, "no buffer");
        return;
    }
    double pitch = (double)clampf(s->pitch, 0.25f, 4.0f);
    double elapsed = s->silentPlayed + (tmnf_audio_now() - s->silentStart);
    if (elapsed >= duration / pitch) {
        tmnf_audio_mark_stopped(s, "silent end");
    }
}

static void start_silent(TmnfAudioSource *s) {
    s->silentStart = tmnf_audio_now();
    s->silentPlayed = 0.0;
    s->processed = s->queueCount;
}

void tmnf_audio_impl_play(TmnfAudioSource *s) {
    if (!s || !s->inUse) return;
    if (s->state == AL_PAUSED) {
        s->state = AL_PLAYING;
        s->backendPushed = 0;
        if (g_audio.engineRunning) {
            /* Apply the current parameters before the player resumes. */
            tmnf_audio_push_source(s);
            tmnf_audio_backend_pause(s->id, 0);
        } else {
            s->silentStart = tmnf_audio_now();
        }
        if (audio_source_log_allowed())
            tmnf_audio_logf("[audio] source %u resume\n", s->id);
        return;
    }
    /* 0.16.10: alSourcePlay on a source that is already streaming is a no-op
     * (the browser port only schedules queued buffers when none are active),
     * so repeated Play calls do not restart the queue from the start. */
    if (s->state == AL_PLAYING && s->queueCount > 0) {
        tmnf_audio_push_source(s);
        return;
    }
    if (s->buffer == 0u && s->queueCount <= 0) {
        tmnf_audio_mark_stopped(s, "no buffer");
        return;
    }
    s->generation++;
    uint32_t gen = s->generation;
    s->state = AL_PLAYING;
    s->backendPushed = 0;
    tmnf_audio_note_source_start();

    double duration = tmnf_audio_source_duration(s);
    size_t samples = 0u;
    ALenum format = 0u;
    ALsizei rate = 0;
    char bname[96];
    bname[0] = '\0';
    if (s->buffer != 0u) {
        TmnfAudioBuffer *b = tmnf_audio_find_buffer(s->buffer);
        if (b && b->data) {
            format = b->format;
            rate = b->freq;
            snprintf(bname, sizeof(bname), "%s", b->name);
            size_t fb = tmnf_audio_frame_bytes(b->format);
            samples = fb ? b->size / fb : 0u;
        }
    } else if (s->queueCount > 0) {
        TmnfAudioBuffer *b = tmnf_audio_find_buffer(s->queue[0]);
        if (b && b->data) {
            format = b->format;
            rate = b->freq;
            snprintf(bname, sizeof(bname), "%s", b->name);
        }
        for (int i = 0; i < s->queueCount; i++) {
            TmnfAudioBuffer *qb = tmnf_audio_find_buffer(s->queue[i]);
            size_t fb = qb ? tmnf_audio_frame_bytes(qb->format) : 0u;
            if (qb && fb) samples += qb->size / fb;
        }
    }

    if (!g_audio.engineRunning) {
        start_silent(s);
        if (audio_source_log_allowed())
            tmnf_audio_logf("[audio] source %u start (silent): file=%s format=%s rate=%d samples=%zu duration=%.3fs gain=%.2f pitch=%.2f loop=%d\n",
                            s->id, bname[0] ? bname : "-", tmnf_audio_format_name(format),
                            (int)rate, samples, duration,
                            (double)s->gain, (double)s->pitch, s->looping);
        return;
    }

    /* 0.16.51: queue the source's gain/pitch/pan before the backend starts the
     * player. The backend worker applies the pending values to the voice
     * before -play, so the first render quantum does not use the pool
     * defaults. */
    tmnf_audio_push_source(s);

    int ok = 0;
    if (s->queueCount <= 0) {
        TmnfAudioBuffer *b = tmnf_audio_find_buffer(s->buffer);
        if (b && b->data) {
            TmnfAudioClip clip = { b->data, b->size, (int)b->format, (int)b->freq, b->id, b->revision };
            ok = tmnf_audio_backend_play_single(s->id, &clip, s->looping, gen,
                                                s->backendVolume, s->backendPitch, s->backendPan);
        }
    } else {
        TmnfAudioClip clips[64];
        int n = 0;
        for (int i = 0; i < s->queueCount && n < 64; i++) {
            TmnfAudioBuffer *b = tmnf_audio_find_buffer(s->queue[i]);
            if (!b || !b->data) continue;
            clips[n].pcm = b->data;
            clips[n].bytes = b->size;
            clips[n].format = (int)b->format;
            clips[n].rate = (int)b->freq;
            clips[n].buffer_id = b->id;
            clips[n].revision = b->revision;
            n++;
        }
        s->processed = 0;
        if (n > 0) ok = tmnf_audio_backend_play_queue(s->id, clips, n, s->looping, gen,
                                                      s->backendVolume, s->backendPitch, s->backendPan);
    }
    if (!ok) {
        /* The backend refused (for example the audio device is gone). Keep
         * running in silent mode so the game does not stop. */
        start_silent(s);
        tmnf_audio_logf("[audio] source %u start (silent fallback): backend refused\n", s->id);
        return;
    }
    if (audio_source_log_allowed())
        tmnf_audio_logf("[audio] source %u start: buffer=%u file=%s format=%s rate=%d samples=%zu duration=%.3fs gain=%.2f pitch=%.2f loop=%d\n",
                        s->id, s->buffer, bname[0] ? bname : "-", tmnf_audio_format_name(format),
                        (int)rate, samples, duration,
                        (double)s->gain, (double)s->pitch, s->looping);
}

void tmnf_audio_impl_stop(TmnfAudioSource *s, int releaseBuffers) {
    (void)releaseBuffers;
    if (!s || !s->inUse) return;
    int wasActive = s->state != AL_STOPPED;
    s->generation++;
    s->state = AL_STOPPED;
    s->silentPlayed = 0.0;
    s->silentStart = 0.0;
    s->processed = s->queueCount;
    if (wasActive) {
        tmnf_audio_note_source_stop();
        tmnf_audio_backend_stop(s->id);
        if (audio_source_log_allowed())
            tmnf_audio_logf("[audio] source %u stop (stopped)\n", s->id);
    }
}

void tmnf_audio_impl_pause(TmnfAudioSource *s) {
    if (!s || !s->inUse || s->state != AL_PLAYING) return;
    if (g_audio.engineRunning) {
        tmnf_audio_backend_pause(s->id, 1);
    } else {
        s->silentPlayed += tmnf_audio_now() - s->silentStart;
    }
    s->state = AL_PAUSED;
    if (audio_source_log_allowed())
        tmnf_audio_logf("[audio] source %u pause\n", s->id);
}

void tmnf_audio_impl_rewind(TmnfAudioSource *s) {
    if (!s || !s->inUse) return;
    int wasActive = (s->state == AL_PLAYING || s->state == AL_PAUSED);
    s->generation++;
    s->state = AL_INITIAL;
    s->silentPlayed = 0.0;
    s->silentStart = 0.0;
    s->processed = 0;
    if (wasActive) tmnf_audio_backend_stop(s->id);
}

/* MARK: Buffers on sources */

void tmnf_audio_queue_clear(TmnfAudioSource *s) {
    if (!s) return;
    for (int i = 0; i < s->queueCount; i++) {
        buffer_release(s->queue[i]);
    }
    free(s->queue);
    s->queue = NULL;
    s->queueCount = 0;
    s->queueCap = 0;
    s->processed = 0;
}

static int queue_push(TmnfAudioSource *s, ALuint id) {
    if (s->queueCount == s->queueCap) {
        int cap = s->queueCap > 0 ? s->queueCap * 2 : 8;
        ALuint *q = (ALuint *)realloc(s->queue, (size_t)cap * sizeof(ALuint));
        if (!q) return 0;
        s->queue = q;
        s->queueCap = cap;
    }
    s->queue[s->queueCount++] = id;
    return 1;
}

void tmnf_audio_set_source_buffer(TmnfAudioSource *s, ALuint bufferId) {
    if (!s || !s->inUse) return;
    if (s->state != AL_STOPPED && s->state != AL_INITIAL) {
        tmnf_audio_impl_stop(s, 0);
    }
    ALuint previous = s->buffer;
    s->buffer = 0u;
    tmnf_audio_queue_clear(s);
    if (bufferId != 0u) {
        TmnfAudioBuffer *b = tmnf_audio_find_buffer(bufferId);
        if (!b) {
            tmnf_audio_set_al_error(AL_INVALID_NAME);
        } else if (b->data) {
            s->buffer = bufferId;
            b->attached++;
            s->state = AL_INITIAL;
            s->processed = 0;
            s->silentPlayed = 0.0;
        }
    }
    if (previous != 0u) buffer_release(previous);
}

void tmnf_audio_impl_queue_buffers(TmnfAudioSource *s, ALsizei n, const ALuint *buffers) {
    if (!s || !s->inUse || n <= 0 || !buffers) return;
    if (s->buffer != 0u) {
        ALuint previous = s->buffer;
        s->buffer = 0u;
        buffer_release(previous);
    }
    for (ALsizei i = 0; i < n; i++) {
        TmnfAudioBuffer *b = tmnf_audio_find_buffer(buffers[i]);
        if (!b || !b->data) {
            tmnf_audio_set_al_error(AL_INVALID_NAME);
            continue;
        }
        if (!queue_push(s, b->id)) {
            tmnf_audio_set_al_error(AL_OUT_OF_MEMORY);
            return;
        }
        b->attached++;
        if ((s->state == AL_PLAYING || s->state == AL_PAUSED) && g_audio.engineRunning) {
            TmnfAudioClip clip = { b->data, b->size, (int)b->format, (int)b->freq, b->id, b->revision };
            tmnf_audio_backend_append_clip(s->id, &clip, s->looping, s->generation);
        }
    }
}

ALuint tmnf_audio_impl_unqueue_buffer(TmnfAudioSource *s) {
    if (!s || s->queueCount <= 0) return 0u;
    ALuint id = s->queue[0];
    for (int i = 1; i < s->queueCount; i++) s->queue[i - 1] = s->queue[i];
    s->queueCount--;
    if (s->processed > 0) s->processed--;
    buffer_release(id);
    return id;
}

/* MARK: Backend callbacks */

void tmnf_audio_on_backend_finished(uint32_t source_id, uint32_t generation) {
    tmnf_audio_lock();
    TmnfAudioSource *s = tmnf_audio_find_source((ALuint)source_id);
    if (s && s->inUse && s->generation == generation && s->state == AL_PLAYING) {
        /* 0.16.42: a queued stream is finished only when every queued buffer has
         * played. The backend reports a round's last buffer done even though the
         * game (COalAudioBufferKeeper::InternalUploadData) has queued more buffers
         * since; TMNF music keeps four 0.25 s buffers queued and refills one every
         * frame. Stopping on that report made the source stop and restart every
         * second (the every-second stutter). */
        if (s->queueCount <= 0 || s->processed >= s->queueCount) {
            tmnf_audio_mark_stopped(s, "done");
        }
    }
    tmnf_audio_unlock();
}

void tmnf_audio_on_backend_buffer_done(uint32_t source_id, uint32_t generation) {
    tmnf_audio_lock();
    TmnfAudioSource *s = tmnf_audio_find_source((ALuint)source_id);
    if (s && s->inUse && s->generation == generation) {
        s->processed++;
        if (s->looping && s->queueCount > 0 && s->processed >= s->queueCount) {
            s->processed = 0;
        }
    }
    tmnf_audio_unlock();
}
