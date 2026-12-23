# TMNF-Native

A native iOS app that runs TrackMania Nations Forever on the phone, with no web view.

The emulator behind it is the browser port by **rstreefland**: https://github.com/rstreefland/tmnf-wasm . He did all the hard work: the x86 core, the x86 to JS translator and the Windows side. This repo takes that work out of the browser and into a native app.

The game itself is not in this repo. The user owns TrackMania Nations Forever on Steam and supplies their own TmForever.exe and game files at runtime. No Steam content is committed here.

Status: step 15.1 — the FPS cap really applies. `FpsCap.mtkPreferredFramesPerSecond` maps 30/60/90/120 to the same value and Uncapped to 0; `GameMetalCoordinator` reads the saved cap (`tmnf.display.fpsCap`, default 60) when the Metal view is created, sets `MTKView.preferredFramesPerSecond`, and applies a new pick at once through the `.fpsCapDidChange` notification (no restart); `tmnf_d3d9_set_fps_cap` paces D3D9 Present to the same cap (0 = uncapped) and `GameFramePacer` lets a game frame loop sleep to it. PR #8 (FPS pill, settings sheet, scrollable top bar) merged. 15.0: RPCRT4 `UuidToStringA` and friends; the stdcall `@N` arg-count fix and binkw32 handlers. 15.0.0 also fixed `WS2_32` (WSAStartup/WSACleanup, socket ordinals), the game screen Log panel (full log, Copy/Export), COM vtable pointers at offset 0, D3D9 method logs and fault diagnostics. Earlier: WINMM timing, `DDRAW` fallback (4-arg `DirectDrawCreateEx`), path mapping, window creation and the message loop; file calls resolve under the app-private Game folder with case-insensitive lookups; Win32 threads, the JIT hook, OpenAL, DirectInput8, the non-blocking message loop and the D3D9/Metal draw path are in the app; architecture in `ARCHITECTURE.md` (see issue #1).
