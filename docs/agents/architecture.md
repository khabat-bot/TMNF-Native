# Architecture: running TmForever.exe on iOS

TMNF-Native is a native iOS emulator app. It runs the original Windows game,
`TmForever.exe` (TrackMania Nations Forever 2.11.26), on the iPhone. It uses a
32-bit x86 interpreter and an arm64 JIT, and its own C code for the Windows,
DirectX 9 and audio calls.

## Goals and rules

- iOS 16.4 or newer, iPhone, sideloaded with a free Apple ID.
- The user supplies their own installer or `TmForever.exe` and game files at
  runtime. Game files live in `Documents/TMNFNative/Game` (visible in the Files
  app). No game files or Steam content are committed.
- Credit for the x86 core, the x86 translator and the Windows side goes to
  **rstreefland** ([tmnf-wasm](https://github.com/rstreefland/tmnf-wasm)).
- StikDebug grants executable memory when it launches the app. The arm64 JIT
  uses that memory; the interpreter runs when it is not available.

## Components

| Area | Files | Notes |
| --- | --- | --- |
| x86 core | `App/Core/x86_core.c`, `x86_mem.h`, `x86_fpu.h`, `x86_sse.h`, `x86_hle.h` | 32-bit x86 interpreter, x87/SSE state and HLE hooks. |
| arm64 JIT | `App/Core/x86_jit_arm64.c` | Translates hot x86 basic blocks to arm64 behind the interpreter's block hook. |
| PE loader and startup | `App/Core/TMNFPeLoader.c`, `TMNFCore.c` | Loads `TmForever.exe` and its modules, starts the game and runs the frame loop. |
| Windows layer | `App/Core/TMNFWin32.c` | C code for the Windows calls the game makes: files, memory, time, threads, messages and more. Game files are mapped from `Documents/TMNFNative/Game`. |
| Networking | `App/Core/TMNFNet.c/.h`, `App/Core/TMNFWin32.c` | Winsock 2 and WinINet handlers, real TCP/UDP sockets, DNS, local IPv4, HTTP/HTTPS with mbedTLS 2.28.9 legacy TLS 1.0. |
| DirectX 9 | `App/Core/TMNFD3D9.c`, `TMNFD3DX.c`, `TMNFShader.c`, `TMNFMetalRenderer.m` | Direct3D 9 calls, shader translation and rendering on Metal. |
| Input | `App/Core/TMNFDInput8.c`, `App/Input/`, `App/Game/GameInputBridge.swift` | DirectInput and Win32 input state, fed by the SwiftUI controls. |
| Audio | `App/Audio/` | OpenAL 1.1 on AVAudioEngine. |
| Installer import | `App/Core/TMNFInno.c`, `lzma_dec.c`, `App/InnoBridge.swift` | Unpacks the official installer. |
| App shell | `App/Screen/`, `App/Game/`, `App/ContentView.swift` | SwiftUI game screen, top bar, Menu, logs and diagnostics. |
| Steam presence | `App/Steam/` | Sign-in and "playing" status on a separate Steam account. |

## Reference implementation

`vendor/tmnf-wasm/` is a source-only reference copy of the browser version by
**rstreefland** (`tmnf-wasm`). It is not built into the app. Its C x86 core is
the base for `App/Core/`; its JavaScript runtime is the behaviour reference for
the native layers:

- `win32.js`, `hle_fast.js` — Windows calls
- `net_win32.js`, `net_bridge.js` — Winsock 2, WinINet, DNS and HTTP/HTTPS reference
- `d3d9.js`, `dx9_shader.js`, `dxt.js`, `webgl2_renderer.js` — Direct3D 9,
  shaders and rendering
- `dinput8.js` — input
- `openal.js` — audio
- `vfs.js`, `opfs_store.js` — file storage
- `inno_extractor.js`, `lzma_dec.c` — installer unpacking

The old `TMNF-iOS` app is a read-only reference for Swift pieces and the
unsigned-IPA workflow.

## Why this design

The interpreter gives a working path on the iPhone without a debugger. The
arm64 JIT runs hot blocks as native code when StikDebug provides executable
memory. The Direct3D 9 and OpenAL calls go to native Metal and AVAudioEngine
code, so the game uses the iPhone GPU and audio stack.
