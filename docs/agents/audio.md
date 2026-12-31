# Native audio layer (OpenAL 1.1 on AVAudioEngine)

`App/Audio/` is the native OpenAL 1.1 implementation for TMNF-Native. The game's OpenAL calls (`TmForever.exe` imports `OpenAL32.dll` directly) go to the C entry points in `TMNFAudio.h`; PCM is played through `AVAudioEngine`.

## How the Win32 layer calls in

- `App/Core/TMNFWin32.c` imports the `OpenAL32.dll` functions through its own table. Point those slots at the functions declared in `App/Audio/TMNFAudio.h` instead of a DLL: names, arguments and types match OpenAL 1.1, with the same Windows sizes (`ALuint`/`ALenum`/`ALCdevice*` etc.). Keep the existing import thunks and let them resolve to these symbols, or call them directly from C. No Objective-C is needed on the game side.
- `alGetProcAddress`/`alcGetProcAddress` return NULL, so the game only uses the functions it imports statically (the list is the one in `TMNFAudio.h`).
- `App/TMNFNative-Bridging-Header.h` includes `Audio/TMNFAudio.h`, so Swift code can call the `tmnf_audio_*` helpers.
- Log lines: every audio line is kept in `tmnf_audio_last_log()` and, with `tmnf_audio_set_win32_log(1)` (the default), also passed to `tmnf_win32_log_line()`, so engine start/stop, source start/stop and errors appear in the existing app log panel. Source start lines include the sound file name (`file=...`) when the game loaded it through OpenAL.
- Self test without the game: `tmnf_audio_self_test_run()` generates a 0.25 s 440 Hz tone, copies it into a buffer, plays it on a source and logs `Audio PASS: buffer=.. samples=.. format=.. rate=.. duration=.. engine=running|silent`. From Swift use `AudioSelfTestRunner.run()` in `AudioSelfTest.swift`; `AppTests/AudioSelfTestTests.swift` runs it in the simulator test step, and the game screen Sound button calls it.

## Behaviour

- Buffers copy their PCM bytes (`alBufferData`): mono/stereo, 8/16 bit, 4–192 kHz (the game's 22050/44100 are covered). The mixer node converts sample rate and channel layout to the output device.
- Each source is `AVAudioPlayerNode -> AVAudioUnitVarispeed -> engine.mainMixerNode`. Gain goes to the player volume, pitch (0.25–4.0) to the varispeed rate, 3D distance attenuation (inverse clamped default, linear, exponent, none) is computed in C from source/listener positions and applied as volume, with a small pan from the X offset. Voices are pre-warmed before the engine starts (`TMNF_AUDIO_VOICE_PREWARM`: 96 chains on device with an idle pool max of 128, 16/32 in the simulator so the self-test stays fast) so the engine graph never changes during a race. The main mixer runs at 0.7 output volume for headroom, and when the system provides `kAudioUnitSubType_PeakLimiter` an `AVAudioUnitEffect` peak limiter is placed between the main mixer and the output node so a sum of full-scale sources cannot clip the output (the engine start line reports `limiter=on|off`; without the limiter the default mixer-to-output connection stays). Non-finite gain/pitch/position values from the game are ignored. On `alDeleteSources` / context close the nodes are stopped, disconnected, detached and released. Since 0.16.51 all node work (play, stop, pause, scheduling, graph changes, engine start/shutdown) runs on a backend serial queue; the OpenAL entry points convert the cached clip, coalesce gain/pitch/pan requests per source and enqueue, then return without waiting for AVAudioEngine (starting or stopping a player on a running engine blocks for about one render quantum). A play carries the source's current volume/pitch/pan in its own work task and a stop keeps pending params, so a source stopped and restarted in the same frame keeps the new sound's settings.
- Diagnostics (0.16.76): a tap on `engine.mainMixerNode` measures the mixed output peak, RMS and clipped samples on the render thread into atomics; every 60-frame game report calls `tmnf_audio_log_mix_snapshot()` which prints `[audio] mix peak=.. rms=.. clip=.. play=..` plus the loudest four playing sources (`s<id> <file> g=<AL_GAIN> p=<AL_PITCH> v=<applied volume> r=<varispeed rate> l=<loop> q=<queued buffers>`, with `x=..` when the source has a non-zero position and `rel` for a relative source). The line is logged every report when `clip>0` or `peak>=0.9`, otherwise every other report. The first non-zero `AL_POSITION` set on a source logs `[audio] source <id> pos=(x,y,z) rel=<n>`, and source start/stop/position log lines keep the first 1200 events (up from 400) so the whole race start and the stops around a loud place are in the exported log.
- Looping uses `AVAudioPlayerNodeBufferLoops` for a single buffer; changing `AL_LOOPING` on a playing single-buffer source no longer restarts the clip: turning looping on keeps the running pass and starts looping the full clip at its end (the completion handler reschedules it with loops), and turning looping off plays only the remaining tail of the current pass once (`backend_single_buffer_tail` from `playerTimeForNodeTime:`), then reports finished; a token ignores the previous schedule's completion. A fixed looping queue repeats its round when every scheduled buffer completes. A streamed queue (buffers appended while playing) schedules each appended buffer once and waits for the next one instead of looping each chunk or its initial round on top of the stream. `alSourcei(AL_LOOPING)` on a playing queued source updates the backend loop flag. Pause/resume, stop, rewind, queue/unqueue and `AL_BUFFERS_PROCESSED` are implemented.
- Audio session: category `.ambient` with `.mixWithOthers` (mixes with other audio, follows the ring switch), activated when the context becomes current and deactivated with notify-others when the context/device closes.
- Silent mode: if session or engine setup fails (for example a simulator with no audio device), `alcMakeContextCurrent` still succeeds. Sources then run on a monotonic clock and report `AL_STOPPED` when their duration (divided by pitch) has elapsed. Nothing throws or crashes.

## Still stubs / limits

- `alcCapture*` (`alcCaptureOpenDevice`, `alcCaptureCloseDevice`, `alcCaptureStart`, `alcCaptureStop`, `alcCaptureSamples`): harmless stubs; open returns NULL, the rest do nothing.
- `alcGetProcAddress`, `alGetProcAddress`: return NULL. `alcIsExtensionPresent`, `alIsExtensionPresent`: return false. Extension strings are empty.
- Doppler (`alDopplerFactor`, `alDopplerVelocity`, `alSpeedOfSound`, source/listener velocity), source cones (`AL_CONE_*`) and `AL_ORIENTATION` are stored but not simulated. `alEnable`/`alDisable`/`alIsEnabled` are no-ops.
- Seeking (`AL_SEC_OFFSET`, `AL_SAMPLE_OFFSET`, `AL_BYTE_OFFSET` writes) is ignored; offsets read back as 0.
- A queued stream must keep one format and sample rate; buffers with another format are skipped when the queue plays. Appending a clip to a playing source is skipped on format mismatch.
- Gain is applied as player volume (clamped 0–1), so gains above 1 are not boosted.

## Not possible to verify without a real device

- Audible output, latency, route changes (speaker/headphones), interruptions and the ring/silent switch behaviour of `.ambient` need a real iPhone. The simulator may start the engine or fall back to silent mode; the self test passes in both cases, so it proves the OpenAL path and logging, not audible sound.

## Files

- `TMNFAudio.h` — public C API (types, constants, all `alc*`/`al*` entry points, `tmnf_audio_*` control and self test).
- `TMNFAudioInternal.h` — shared state for the C files.
- `TMNFAudioContext.c` — device/context, global AL state, errors, log buffer, capture stubs.
- `TMNFAudioObjects.c` — buffers, sources, attenuation, play/pause/stop/rewind, queueing, backend callbacks.
- `TMNFAudioAPI.c` — `alGen*`, `alDelete*`, `alBufferData`, `alSource*`, `alGetSource*`, `alListener*`.
- `TMNFAudioSelfTest.c` — 440 Hz self test.
- `TMNFAudioBackend.h` — C interface between the front-end and the engine backend.
- `TMNFAudioBackendInternal.h` — Objective-C class declarations shared by the backend files.
- `TMNFAudioMixer.m` — source nodes, PCM conversion, scheduling.
- `TMNFAudioBackend.m` — AVAudioSession, AVAudioEngine start/stop, backend entry points.
- `AudioSelfTest.swift` — Swift wrapper (`AudioSelfTestRunner`).
