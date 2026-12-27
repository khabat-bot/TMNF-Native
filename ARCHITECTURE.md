# How TMNF-Native works

TMNF-Native is a native iPhone app that runs TrackMania Nations Forever 2.11.26 (`TmForever.exe`). It has no web view and no browser runtime.

## The pieces

- **x86 emulator.** The game is a 32-bit Windows program, so the app runs it through an x86 emulator. That work comes from [tmnf-wasm](https://github.com/rstreefland/tmnf-wasm) by **rstreefland** (Rhys Streefland). Credit for the x86 core, the x86 translator and the Windows side goes to him.
- **Interpreter and JIT.** The app starts with a C interpreter that runs the Windows program on the iPhone. Hot blocks can run as native ARM64 code through a JIT. The JIT only works when StikDebug starts the app (StikDebug attaches a debugger that allows executable memory). Without StikDebug, the interpreter runs instead.
- **Windows layer.** A small layer replaces the Windows functions the game calls (files, memory, time, input, and more). Game files live in the app's private storage, not in the Files app.
- **Graphics.** The game's Direct3D 9 calls are translated to Metal. Shaders are translated to Metal shaders.
- **Audio.** The game's OpenAL calls go to a native audio layer built on AVAudioEngine.
- **Controls and UI.** A SwiftUI game screen shows the game, touch buttons, a cursor mode, an on-screen keyboard, and a Menu for settings, game files, logs and diagnostics.

## What you need to run it

- iPhone on iOS 16.4 or newer.
- Your own TrackMania Nations Forever game files. None are included in this repo.
- A free Apple ID to sign the unsigned IPA. Free signing lasts 7 days, then you must sign again.

The game is offline today: online play and Steam playing status are not finished.

## More technical detail

The full technical design, subsystem notes, build rules and history are for AI agents and developers:

- [AGENTS.md](AGENTS.md) — start here
- [docs/agents/](docs/agents/) — architecture, core/JIT, audio, input, screen, Steam, UI rules, status history
