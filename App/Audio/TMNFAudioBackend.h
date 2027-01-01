#ifndef TMNF_AUDIO_BACKEND_H
#define TMNF_AUDIO_BACKEND_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* One PCM clip (pcm points to the copied buffer data in the C front-end). */
typedef struct TmnfAudioClip {
    const uint8_t *pcm;
    size_t bytes;
    int format; /* AL_FORMAT_*; 0x1100..0x1103 only */
    int rate;
    /* 0.16.49: OpenAL buffer id and data revision for the converted-buffer
     * cache; 0 opts out (the self test and test clips leave these zero). */
    uint32_t buffer_id;
    uint32_t revision;
} TmnfAudioClip;

/* Backend interface between the OpenAL front-end (TMNFAudio*.c) and the
 * AVAudioEngine implementation (TMNFAudioBackend.m). All return 1 on success
 * and 0 when the engine is not running (silent mode). Since 0.16.51 the play,
 * stop, pause, append and parameter calls only enqueue work on the backend's
 * serial queue and return at once; the node work runs there. */

int tmnf_audio_backend_start(void);
int tmnf_audio_backend_is_running(void);
/* 0.16.8: output session/format check for the audio self-test. Returns 1 when
 * the session category is Playback. */
int tmnf_audio_backend_output_setup(int *running, char *category, size_t cap,
                                    double *rate, unsigned *channels);
void tmnf_audio_backend_shutdown(void);

void tmnf_audio_backend_destroy_source(uint32_t source_id);
int tmnf_audio_backend_play_single(uint32_t source_id, const TmnfAudioClip *clip,
                                   int looping, uint32_t generation,
                                   float volume, float pitch, float pan);
int tmnf_audio_backend_play_queue(uint32_t source_id, const TmnfAudioClip *clips,
                                  int count, int looping, uint32_t generation,
                                  float volume, float pitch, float pan);
int tmnf_audio_backend_append_clip(uint32_t source_id, const TmnfAudioClip *clip,
                                   int looping, uint32_t generation);
void tmnf_audio_backend_update_source(uint32_t source_id, float volume, float pitch, float pan);
void tmnf_audio_backend_set_looping(uint32_t source_id, int looping);
void tmnf_audio_backend_pause(uint32_t source_id, int paused);
void tmnf_audio_backend_stop(uint32_t source_id);

/* Test only: reads a backend voice's current volume, varispeed rate and pan
 * after draining the work queue. Returns 1 when the voice exists. */
int tmnf_audio_backend_test_source_params(uint32_t source_id, float *volume,
                                          float *pitch, float *pan);

/* 0.16.76: reads and clears the main mixer output level measured since the
 * last call: peak and RMS amplitude (full scale is 1.0) and how many samples
 * went past full scale. All zero when the level meter is not installed. */
void tmnf_audio_backend_take_level(float *peak, float *rms, uint32_t *clipped);

/* 0.16.49: diagnostics counters for the frame log: a source graph connect (new
 * node or format reconnect, and whether it restarted the engine) and an engine
 * restart from backend_ensure_engine_running. Implemented in TMNFAudioContext.c. */
void tmnf_audio_note_backend_connect(int restarted);
void tmnf_audio_note_backend_restart(void);

/* Callbacks from the backend into the OpenAL front-end (TMNFAudioSourceState.c). */
void tmnf_audio_on_backend_finished(uint32_t source_id, uint32_t generation);
void tmnf_audio_on_backend_buffer_done(uint32_t source_id, uint32_t generation);

#ifdef __cplusplus
}
#endif

#endif
