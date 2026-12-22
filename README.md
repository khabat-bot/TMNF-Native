# TMNF-Native

A native iOS app that runs TrackMania Nations Forever on the phone, with no web view.

The emulator behind it is the browser port by **rstreefland**: https://github.com/rstreefland/tmnf-wasm . He did all the hard work: the x86 core, the x86 to JS translator and the Windows side. This repo takes that work out of the browser and into a native app.

The game itself is not in this repo. The user owns TrackMania Nations Forever on Steam and supplies their own TmForever.exe and game files at runtime. No Steam content is committed here.

Status: step 7 — the WebAssembly Win32 call layer is in C: real game startup continues past missing calls with safe defaults, logs missing calls once, detects GetProcAddress loops, has a 256 MB guest memory / 144 MB heap, and runs a frame loop toward D3D9 / Metal Present. Installer import, D3D9 exports, DX9 shader translation and a Metal synthetic-triangle renderer are in the app; architecture in `ARCHITECTURE.md` (see issue #1).
