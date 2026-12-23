# TMNF-Native

A native iOS app that runs TrackMania Nations Forever on the phone, with no web view.

The emulator behind it is the browser port by **rstreefland**: https://github.com/rstreefland/tmnf-wasm . He did all the hard work: the x86 core, the x86 to JS translator and the Windows side. This repo takes that work out of the browser and into a native app.

The game itself is not in this repo. The user owns TrackMania Nations Forever on Steam and supplies their own TmForever.exe and game files at runtime. No Steam content is committed here.

Status: step 11.0 — WINMM timing (`timeGetDevCaps`, `timeBeginPeriod`, `timeEndPeriod`, `timeGetTime`) is wired, and `DDRAW.DLL!DirectDrawCreateEx` / `DirectDrawCreate` return a clean failed HRESULT (0x80004005) with `*lplpDD=0` so the game falls back to Direct3D 9. Startup now logs `[game] start: ...` and `[game] stop: ...` around the imported exe entry, and `RegisterClassExW`, `RegisterClassW/A` plus `CreateWindowExW/A` are wired into the message loop so D3D9 device creation can be reached. Path mapping strips `TrackMania/`, `C:\Users\Player\Documents`, `TmForever`, `TMNFNative/Game` and nested container prefixes so `Nadeo.ini` and game files resolve inside the unpacked Game folder. Unknown Win32 calls log a loud warning with a guessed `nargs` (4 for unknown stdcall), pop a safe amount and return a failure code for HRESULT/registry functions. Earlier: file calls resolve under the app-private Game folder with case-insensitive component lookups and `\` separators; existing unpacked game files are read-only and Config/Temp/new files are writable; Win32 threads, the JIT hook, OpenAL, DirectInput8, the non-blocking message loop and the D3D9/Metal draw path are in the app; architecture in `ARCHITECTURE.md` (see issue #1).
