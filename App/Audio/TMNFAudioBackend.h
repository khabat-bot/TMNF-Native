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
} TmnfAudioClip;

/* Backend interface between the OpenAL front-end (TMNFAudio*.c) and the
 * AVAudioEngine implementation (TMNFAudioBackend.m). All return 1 on success
 * and 0 when the engine is not running (silent mode). */

int tmnf_audio_backend_start(void);
int tmnf_audio_backend_is_running(void);
/* 0.16.8: output session/format check for the audio self-test. Returns 1 when
 * the session category is Playback. */
int tmnf_audio_backend_output_setup(int *running, char *category, size_t cap,
                                    double *rate, unsigned *channels);
void tmnf_audio_backend_shutdown(void);

void tmnf_audio_backend_destroy_source(uint32_t source_id);
int tmnf_audio_backend_play_single(uint32_t source_id, const TmnfAudioClip *clip,
                                   int looping, uint32_t generation);
int tmnf_audio_backend_play_queue(uint32_t source_id, const TmnfAudioClip *clips,
                                  int count, int looping, uint32_t generation);
int tmnf_audio_backend_append_clip(uint32_t source_id, const TmnfAudioClip *clip,
                                   int looping, uint32_t generation);
void tmnf_audio_backend_update_source(uint32_t source_id, float volume, float pitch, float pan);
void tmnf_audio_backend_pause(uint32_t source_id, int paused);
void tmnf_audio_backend_stop(uint32_t source_id);

/* Callbacks from the backend into the OpenAL front-end (TMNFAudioSourceState.c). */
void tmnf_audio_on_backend_finished(uint32_t source_id, uint32_t generation);
void tmnf_audio_on_backend_buffer_done(uint32_t source_id, uint32_t generation);

#ifdef __cplusplus
}
#endif

#endif
