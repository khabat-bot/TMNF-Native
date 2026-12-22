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
    int passed = (current && bufferOk && sourceOk && playingOk) ? 1 : 0;
    free(pcm);

    g_self_test.passed = passed;
    g_self_test.buffer_id = buffer;
    g_self_test.source_id = source;
    g_self_test.sample_count = samples;
    g_self_test.sample_rate = rate;
    g_self_test.format = AL_FORMAT_MONO16;
    g_self_test.duration_seconds = (double)samples / (double)rate;
    g_self_test.engine_running = engine;
    snprintf(g_self_test.summary, sizeof(g_self_test.summary),
             "Audio %s: buffer=%u samples=%u format=%s rate=%u duration=%.3fs engine=%s",
             passed ? "PASS" : "FAIL", (unsigned)buffer, (unsigned)samples,
             tmnf_audio_format_name(AL_FORMAT_MONO16), (unsigned)rate,
             (double)samples / (double)rate, engine ? "running" : "silent");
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
