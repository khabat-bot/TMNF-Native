# How TMNF-Native works

TMNF-Native is a native iPhone **emulator app**. It runs the original Windows game, `TmForever.exe` (TrackMania Nations Forever 2.11.26), on the iPhone. It uses a 32-bit x86 interpreter and an arm64 JIT, and its own C code for the Windows, DirectX 9 and audio calls.

## The pieces

- **x86 emulator.** The game is a 32-bit Windows program. The app runs it through an x86 emulator. The x86 core, the x86 translator and the Windows side come from [tmnf-wasm](https://github.com/rstreefland/tmnf-wasm) by **rstreefland** (Rhys Streefland). All credit for that work goes to him.
- **Interpreter and JIT.** The app starts with a C interpreter. Hot blocks can run as native ARM64 code through a JIT. The JIT only works when StikDebug starts the app (StikDebug attaches a debugger that allows executable memory). Without StikDebug, the interpreter runs instead.
- **Windows layer.** The app has its own C code for the Windows functions the game calls (files, memory, time, input, and more). Game files live in `Documents/TMNFNative/Game`, visible in the Files app.
- **Graphics.** The app has its own C code for Direct3D 9. It translates the game's Direct3D 9 calls to Metal and the game's shaders to Metal shaders.
- **Audio.** The app has its own C code for the game's OpenAL calls, built on AVAudioEngine.
- **Networking.** The app has its own C code for the game's Winsock 2 and WinINet calls. It uses the phone's internet connection for TCP and UDP sockets, DNS and HTTP/HTTPS, with legacy TLS 1.0 for the Nadeo master servers.
- **Controls and UI.** A SwiftUI game screen shows the game, touch buttons, a cursor mode, an on-screen keyboard, and a Menu for settings, game files, logs and diagnostics.

## What you need to run it

- iPhone on iOS 16.4 or newer.
- Your own TrackMania Nations Forever game files. None are included in this repo.
- A free Apple ID to sign the unsigned IPA. Free signing lasts 7 days, then you must sign again.

The game can be played offline and online. Online play connects to the Nadeo master and game servers over the internet.

## More technical detail

The full technical design, subsystem notes, build rules and history are for AI agents and developers:

- [AGENTS.md](AGENTS.md) — start here
- [docs/agents/](docs/agents/) — architecture, core/JIT, audio, input, screen, Steam, UI rules, status history
