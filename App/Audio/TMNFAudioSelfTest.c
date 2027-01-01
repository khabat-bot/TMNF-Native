#include "TMNFAudioInternal.h"

/* Self test: a short 440 Hz tone goes into an OpenAL buffer, plays on a
 * source, and every step is logged. It needs no game files. */

static TmnfAudioSelfTestResult g_self_test;

const TmnfAudioSelfTestResult *tmnf_audio_self_test_run(void) {
    memset(&g_self_test, 0, sizeof(g_self_test));
    tmnf_audio_clear_log();
    tmnf_audio_logf("[audio] self test start: tone=440Hz\n");

    const ALuint rate = 44100u;
    const ALuint samples = 11025u; /* 0.25 s */
    const size_t bytes = (size_t)samples * 2u; /* MONO16 */
    const double twoPi = 6.283185307179586;

    int16_t *pcm = (int16_t *)malloc(bytes);
    if (!pcm) {
        snprintf(g_self_test.summary, sizeof(g_self_test.summary), "Audio FAIL: out of memory");
        tmnf_audio_logf("[audio] self test FAIL: out of memory\n");
        return &g_self_test;
    }
    const ALuint fade = 220u;
    for (ALuint i = 0u; i < samples; i++) {
        double t = (double)i / (double)rate;
        double env = 1.0;
        if (i < fade) env = (double)i / (double)fade;
        if (i + fade > samples) env = (double)(samples - i) / (double)fade;
        double v = sin(twoPi * 440.0 * t) * 0.35 * env;
        pcm[i] = (int16_t)(v * 32767.0);
    }

    ALCdevice *device = alcOpenDevice(NULL);
    ALCcontext *context = device ? alcCreateContext(device, NULL) : NULL;
    int current = 0;
    if (context && alcMakeContextCurrent(context)) current = 1;

    ALuint buffer = 0u;
    ALuint source = 0u;
    int bufferOk = 0;
    int sourceOk = 0;
    int playingOk = 0;

    alGetError();
    alGenBuffers(1, &buffer);
    bufferOk = (buffer != 0u && alGetError() == AL_NO_ERROR) ? 1 : 0;
    if (bufferOk) {
        alBufferData(buffer, AL_FORMAT_MONO16, pcm, (ALsizei)bytes, (ALsizei)rate);
        bufferOk = (alGetError() == AL_NO_ERROR) ? 1 : 0;
    }
    if (bufferOk) {
        alGetError();
        alGenSources(1, &source);
        sourceOk = (source != 0u && alGetError() == AL_NO_ERROR) ? 1 : 0;
    }
    if (sourceOk) {
        alSourcei(source, AL_BUFFER, (ALint)buffer);
        alSourcef(source, AL_GAIN, 0.2f);
        alGetError();
        alSourcePlay(source);
        sourceOk = (alGetError() == AL_NO_ERROR) ? 1 : 0;
        ALint state = 0;
        alGetSourcei(source, AL_SOURCE_STATE, &state);
        playingOk = (state == AL_PLAYING) ? 1 : 0;
    }

    int engine = tmnf_audio_engine_running();

    /* 0.16.8: query every standard ALC integer attribute the game asks for
     * at startup; ALC_INVALID_ENUM here was logged as ALC error 0xA003. */
    int alc_ok = 1;
    if (device) {
        (void)alcGetError(device);
        static const ALCenum kAlcParams[] = {
            ALC_MAJOR_VERSION, ALC_MINOR_VERSION, ALC_FREQUENCY, ALC_REFRESH,
            ALC_SYNC, ALC_MONO_SOURCES, ALC_STEREO_SOURCES, ALC_CAPTURE_SAMPLES,
        };
        for (size_t i = 0u; i < sizeof(kAlcParams) / sizeof(kAlcParams[0]); i++) {
            ALCint v = -1;
            alcGetIntegerv(device, kAlcParams[i], 1, &v);
            if (alcGetError(device) != ALC_NO_ERROR) alc_ok = 0;
        }
        ALCint attrs_size = 0;
        ALCint attrs[8];
        for (int i = 0; i < 8; i++) attrs[i] = 0;
        alcGetIntegerv(device, ALC_ATTRIBUTES_SIZE, 1, &attrs_size);
        if (alcGetError(device) != ALC_NO_ERROR) alc_ok = 0;
        ALCsizei asz = (attrs_size > 0 && attrs_size <= 8) ? attrs_size : 7;
        alcGetIntegerv(device, ALC_ALL_ATTRIBUTES, asz, attrs);
        if (alcGetError(device) != ALC_NO_ERROR) alc_ok = 0;
    } else {
        alc_ok = 0;
    }

    int output_running = 0;
    char output_category[32];
    output_category[0] = '\0';
    double output_rate = 0.0;
    unsigned output_channels = 0u;
    int output_setup = tmnf_audio_backend_output_setup(&output_running, output_category,
                                                       sizeof(output_category),
                                                       &output_rate, &output_channels);
    tmnf_audio_logf("[audio] output setup: category=%s engine=%s rate=%.0f channels=%u alc_ok=%d\n",
                    output_category[0] ? output_category : "unknown",
                    output_running ? "running" : "silent", output_rate, output_channels, alc_ok);

    /* 0.16.9: the menu log showed alGenSources(75) right after
     * alBufferData(buffer 3, MONO16, 1024 bytes) and then hundreds of
     * AL_OUT_OF_MEMORY lines because the source pool held only 128 sources.
     * Allocate well past the old limits and check every id and error. */
    int alloc_ok = 0;
    {
        enum { ALLOC_BUFFERS = 16, ALLOC_SOURCES = 256, ALLOC_EXTRA = 75 };
        ALuint ab[ALLOC_BUFFERS];
        ALuint as[ALLOC_SOURCES];
        ALuint ax[ALLOC_EXTRA];
        for (int i = 0; i < ALLOC_BUFFERS; i++) ab[i] = 0u;
        for (int i = 0; i < ALLOC_SOURCES; i++) as[i] = 0u;
        for (int i = 0; i < ALLOC_EXTRA; i++) ax[i] = 0u;
        (void)alGetError();
        alGenBuffers(ALLOC_BUFFERS, ab);
        ALenum e_buf = alGetError();
        alBufferData(ab[3], AL_FORMAT_MONO16, pcm, 1024, (ALsizei)rate);
        ALenum e_data = alGetError();
        ALint got_size = 0;
        alGetBufferi(ab[3], AL_SIZE, &got_size);
        ALenum e_query = alGetError();
        alGenSources(ALLOC_SOURCES, as);
        ALenum e_src = alGetError();
        alGenSources(ALLOC_EXTRA, ax);
        ALenum e_extra = alGetError();
        int ids_ok = 1;
        for (int i = 0; i < ALLOC_BUFFERS; i++) if (ab[i] == 0u) ids_ok = 0;
        for (int i = 0; i < ALLOC_SOURCES; i++) if (as[i] == 0u) ids_ok = 0;
        for (int i = 0; i < ALLOC_EXTRA; i++) if (ax[i] == 0u) ids_ok = 0;
        alloc_ok = (ids_ok && got_size == 1024 && e_buf == AL_NO_ERROR && e_data == AL_NO_ERROR &&
                    e_query == AL_NO_ERROR && e_src == AL_NO_ERROR &&
                    e_extra == AL_NO_ERROR) ? 1 : 0;
        tmnf_audio_logf("[audio] alloc test %s: buffers=%d sources=%d+%d buffer_3=%d bytes ids_ok=%d "
                        "err=0x%04X/0x%04X/0x%04X/0x%04X\n",
                        alloc_ok ? "PASS" : "FAIL", ALLOC_BUFFERS, ALLOC_SOURCES, ALLOC_EXTRA,
                        (int)got_size, ids_ok, (unsigned)e_buf, (unsigned)e_data,
                        (unsigned)e_src, (unsigned)e_extra);
        (void)alGetError();
        alDeleteSources(ALLOC_EXTRA, ax);
        alDeleteSources(ALLOC_SOURCES, as);
        alDeleteBuffers(ALLOC_BUFFERS, ab);
        (void)alGetError();
    }

    int passed = (current && bufferOk && sourceOk && playingOk && alc_ok && alloc_ok) ? 1 : 0;
    free(pcm);

    g_self_test.passed = passed;
    g_self_test.buffer_id = buffer;
    g_self_test.source_id = source;
    g_self_test.sample_count = samples;
    g_self_test.sample_rate = rate;
    g_self_test.format = AL_FORMAT_MONO16;
    g_self_test.duration_seconds = (double)samples / (double)rate;
    g_self_test.engine_running = engine;
    g_self_test.output_setup = output_setup;
    g_self_test.output_running = output_running;
    g_self_test.output_rate = output_rate;
    g_self_test.output_channels = output_channels;
    g_self_test.alc_ok = alc_ok;
    g_self_test.alloc_ok = alloc_ok;
    snprintf(g_self_test.summary, sizeof(g_self_test.summary),
             "Audio %s: buffer=%u samples=%u format=%s rate=%u duration=%.3fs engine=%s alc=%s alloc=%s output=%s",
             passed ? "PASS" : "FAIL", (unsigned)buffer, (unsigned)samples,
             tmnf_audio_format_name(AL_FORMAT_MONO16), (unsigned)rate,
             (double)samples / (double)rate, engine ? "running" : "silent",
             alc_ok ? "ok" : "error", alloc_ok ? "ok" : "error",
             output_setup ? "playback" : "other");
    tmnf_audio_logf("[audio] self test %s\n", g_self_test.summary);

    /* Clean up so the app starts with a clean audio state. */
    if (source != 0u) {
        alSourceStop(source);
        ALuint tmp = source;
        alDeleteSources(1, &tmp);
    }
    if (buffer != 0u) {
        ALuint tmp = buffer;
        alDeleteBuffers(1, &tmp);
    }
    if (context) {
        alcMakeContextCurrent(NULL);
        alcDestroyContext(context);
    }
    if (device) alcCloseDevice(device);
    return &g_self_test;
}

/* 0.16.42: a queued stream must not stop when the backend reports one buffer
 * done while more buffers remain queued. TMNF's music streamer keeps four
 * 0.25 s buffers queued (COalAudioBufferKeeper) and refills them every frame;
 * the old finish path stopped the source and restarted it every second. */
int tmnf_audio_queue_finish_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    int created = 0, play_ok = 0, mid_ok = 0, end_ok = 0;

    ALCdevice *device = alcOpenDevice(NULL);
    ALCcontext *context = device ? alcCreateContext(device, NULL) : NULL;
    if (context && alcMakeContextCurrent(context)) created = 1;

    ALuint buffers[2] = { 0u, 0u };
    ALuint source = 0u;
    if (created) {
        /* 1 s of silence per buffer so the silent-mode clock cannot expire
         * them while the test runs. */
        const size_t bytes = 44100u * 2u;
        int16_t *pcm = (int16_t *)calloc(1u, bytes);
        if (pcm) {
            (void)alGetError();
            alGenBuffers(2, buffers);
            for (int i = 0; i < 2; i++) {
                alBufferData(buffers[i], AL_FORMAT_MONO16, pcm, (ALsizei)bytes, 44100);
            }
            alGenSources(1, &source);
            if (source != 0u && buffers[0] != 0u && buffers[1] != 0u) {
                alSourceQueueBuffers(source, 2, buffers);
                alSourcePlay(source);
                play_ok = 1;
            }
            free(pcm);
        }
    }

    if (play_ok && source != 0u) {
        TmnfAudioSource *s = tmnf_audio_find_source(source);
        if (s) {
            uint32_t gen = s->generation;
            /* The silent-mode start marks every queued buffer processed; the
             * backend path starts at 0 and reports completions one by one. */
            s->processed = 0;
            /* First buffer done while the second is still queued: the stream
             * must stay playing. */
            tmnf_audio_on_backend_buffer_done(source, gen);
            tmnf_audio_on_backend_finished(source, gen);
            ALint state = 0, processed = 0;
            alGetSourcei(source, AL_SOURCE_STATE, &state);
            alGetSourcei(source, AL_BUFFERS_PROCESSED, &processed);
            mid_ok = (state == AL_PLAYING && processed == 1) ? 1 : 0;
            /* Last queued buffer done: now the source stops. */
            tmnf_audio_on_backend_buffer_done(source, gen);
            tmnf_audio_on_backend_finished(source, gen);
            alGetSourcei(source, AL_SOURCE_STATE, &state);
            end_ok = (state == AL_STOPPED) ? 1 : 0;
        }
    }

    int pass = (created && play_ok && mid_ok && end_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "audio queue finish self-test %s: created=%d play_ok=%d mid_ok=%d end_ok=%d",
                 pass ? "PASS" : "FAIL", created, play_ok, mid_ok, end_ok);
    }

    if (source != 0u) {
        alSourceStop(source);
        ALuint tmp = source;
        alDeleteSources(1, &tmp);
    }
    if (buffers[0] != 0u || buffers[1] != 0u) {
        alDeleteBuffers(2, buffers);
    }
    if (context) {
        alcMakeContextCurrent(NULL);
        alcDestroyContext(context);
    }
    if (device) alcCloseDevice(device);
    return pass;
}

/* 0.16.73: non-finite AL_GAIN/AL_PITCH/AL_POSITION values from the game must
 * not turn into a full-volume NaN (or corrupt the source), and toggling
 * AL_LOOPING on a playing source must be accepted. */
int tmnf_audio_source_param_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    int created = 0, values_ok = 0, loop_ok = 0, finite_ok = 0;
    ALCdevice *device = alcOpenDevice(NULL);
    ALCcontext *context = device ? alcCreateContext(device, NULL) : NULL;
    if (context && alcMakeContextCurrent(context)) created = 1;
    ALuint buffer = 0u, source = 0u;
    if (created) {
        const size_t pcm_bytes = 44100u * 2u; /* 1 s of silence */
        int16_t *pcm = (int16_t *)calloc(1u, pcm_bytes);
        if (pcm) {
            (void)alGetError();
            alGenBuffers(1, &buffer);
            alGenSources(1, &source);
            if (buffer != 0u && source != 0u) {
                alBufferData(buffer, AL_FORMAT_MONO16, pcm, (ALsizei)pcm_bytes, 44100);
                alSourcei(source, AL_BUFFER, (ALint)buffer);
                alSourcef(source, AL_GAIN, 0.5f);
                alSourcef(source, AL_PITCH, 1.25f);
                alSource3f(source, AL_POSITION, 1.0f, 2.0f, 3.0f);
                alListenerf(AL_GAIN, 1.0f);
                /* Invalid floats must be ignored, like the browser port's
                 * Number.isFinite guard. */
                alSourcef(source, AL_GAIN, NAN);
                alSourcef(source, AL_PITCH, INFINITY);
                alSource3f(source, AL_POSITION, NAN, 2.0f, 3.0f);
                alSourcef(source, AL_ROLLOFF_FACTOR, NAN);
                alListenerf(AL_GAIN, NAN);
                ALfloat gain = 0.0f, pitch = 0.0f, rolloff = 0.0f;
                alGetSourcef(source, AL_GAIN, &gain);
                alGetSourcef(source, AL_PITCH, &pitch);
                alGetSourcef(source, AL_ROLLOFF_FACTOR, &rolloff);
                values_ok = (isfinite(gain) && fabsf(gain - 0.5f) < 0.0001f &&
                             isfinite(pitch) && fabsf(pitch - 1.25f) < 0.0001f &&
                             isfinite(rolloff) && fabsf(rolloff - 1.0f) < 0.0001f &&
                             isfinite(g_audio.listener.gain)) ? 1 : 0;
                alSourcePlay(source);
                ALint state = 0;
                alGetSourcei(source, AL_SOURCE_STATE, &state);
                int playing = (state == AL_PLAYING) ? 1 : 0;
                alSourcei(source, AL_LOOPING, 1);
                ALint looping = 0;
                alGetSourcei(source, AL_LOOPING, &looping);
                loop_ok = (playing && looping == 1) ? 1 : 0;
                TmnfAudioSource *s = tmnf_audio_find_source(source);
                if (s) {
                    tmnf_audio_push_source(s);
                    finite_ok = (isfinite(s->backendVolume) && s->backendVolume >= 0.0f &&
                                 s->backendVolume <= 1.0f && isfinite(s->backendPitch) &&
                                 isfinite(s->backendPan)) ? 1 : 0;
                }
            }
            free(pcm);
        }
    }
    int pass = (created && values_ok && loop_ok && finite_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "audio source param self-test %s: created=%d values_ok=%d loop_ok=%d finite_ok=%d",
                 pass ? "PASS" : "FAIL", created, values_ok, loop_ok, finite_ok);
    }
    if (source != 0u) {
        alSourceStop(source);
        ALuint tmp = source;
        alDeleteSources(1, &tmp);
    }
    if (buffer != 0u) {
        ALuint tmp = buffer;
        alDeleteBuffers(1, &tmp);
    }
    if (context) {
        alcMakeContextCurrent(NULL);
        alcDestroyContext(context);
    }
    if (device) alcCloseDevice(device);
    return pass;
}


/* 0.16.75: TMNF retriggers a source by calling alSourceStop and alSourcePlay
 * in the same frame (surface loops, gear changes, impacts, whooshes). The
 * queued release task used to clear the pending gain/pitch of the new sound,
 * leaving the reused voice at full volume. */
int tmnf_audio_retrigger_param_self_test(char *log, size_t log_cap) {
    if (log && log_cap > 0u) log[0] = '\0';
    int created = 0, engine = 0, initial_ok = 0, retrigger_ok = 0;
    ALCdevice *device = alcOpenDevice(NULL);
    ALCcontext *context = device ? alcCreateContext(device, NULL) : NULL;
    if (context && alcMakeContextCurrent(context)) created = 1;
    ALuint buffer = 0u, source = 0u;
    if (created) {
        const size_t pcm_bytes = 44100u * 2u; /* 1 s of silence */
        int16_t *pcm = (int16_t *)calloc(1u, pcm_bytes);
        if (pcm) {
            (void)alGetError();
            alGenBuffers(1, &buffer);
            alGenSources(1, &source);
            if (buffer != 0u && source != 0u) {
                alBufferData(buffer, AL_FORMAT_MONO16, pcm, (ALsizei)pcm_bytes, 44100);
                alSourcei(source, AL_BUFFER, (ALint)buffer);
                alSourcei(source, AL_SOURCE_RELATIVE, 1);
                alListenerf(AL_GAIN, 1.0f);
                alSourcef(source, AL_GAIN, 0.25f);
                alSourcef(source, AL_PITCH, 1.5f);
                engine = tmnf_audio_backend_is_running();
                alSourcePlay(source);
                if (!engine) {
                    /* Silent mode has no backend voice to inspect. */
                    initial_ok = 1;
                    retrigger_ok = 1;
                } else {
                    float volume = -1.0f, pitch = -1.0f, pan = 0.0f;
                    if (tmnf_audio_backend_test_source_params(source, &volume, &pitch, &pan) &&
                        fabsf(volume - 0.25f) < 0.01f && fabsf(pitch - 1.5f) < 0.01f) {
                        initial_ok = 1;
                    }
                    retrigger_ok = initial_ok;
                    for (int i = 0; i < 16 && retrigger_ok; i++) {
                        alSourceStop(source);
                        alSourcePlay(source);
                        volume = -1.0f;
                        pitch = -1.0f;
                        pan = 0.0f;
                        if (!tmnf_audio_backend_test_source_params(source, &volume, &pitch, &pan) ||
                            fabsf(volume - 0.25f) > 0.01f || fabsf(pitch - 1.5f) > 0.01f) {
                            retrigger_ok = 0;
                        }
                    }
                }
            }
            free(pcm);
        }
    }
    int pass = (created && initial_ok && retrigger_ok) ? 1 : 0;
    if (log && log_cap > 0u) {
        snprintf(log, log_cap,
                 "audio retrigger self-test %s: created=%d engine=%d initial_ok=%d retrigger_ok=%d",
                 pass ? "PASS" : "FAIL", created, engine, initial_ok, retrigger_ok);
    }
    if (source != 0u) {
        alSourceStop(source);
        ALuint tmp = source;
        alDeleteSources(1, &tmp);
    }
    if (buffer != 0u) {
        ALuint tmp = buffer;
        alDeleteBuffers(1, &tmp);
    }
    if (context) {
        alcMakeContextCurrent(NULL);
        alcDestroyContext(context);
    }
    if (device) alcCloseDevice(device);
    return pass;
}
