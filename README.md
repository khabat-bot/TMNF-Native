# TMNF-Native

A native iOS app that runs TrackMania Nations Forever on the phone, with no web view.

The emulator behind it is the browser port by **rstreefland**: https://github.com/rstreefland/tmnf-wasm . He did all the hard work: the x86 core, the x86 to JS translator and the Windows side. This repo takes that work out of the browser and into a native app.

The game itself is not in this repo. The user owns TrackMania Nations Forever on Steam and supplies their own TmForever.exe and game files at runtime. No Steam content is committed here.

Status: step 8.1 — Fiber Local Storage (FLS) has its own index space (separate from TLS), `FlsGetValue` returns the stored `FlsSetValue` value, `FlsFree` clears it, and last-20 Win32 call logs include return values. The real Direct3D 9 draw path is wired to Metal: vertex/index buffers, textures with lock/unlock, FVF/vertex declarations, transforms, viewport, render states, DrawPrimitive/Indexed/UP, Clear and Present; a synthetic textured triangle + quad draw test verifies Metal pixels. The WebAssembly Win32 call layer, installer import, D3D9 exports, DX9 shader translation and a Metal synthetic-triangle renderer are in the app; architecture in `ARCHITECTURE.md` (see issue #1).
