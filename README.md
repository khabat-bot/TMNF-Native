# TMNF-Native

A native iOS app that runs TrackMania Nations Forever on the phone, with no web view.

The emulator behind it is the browser port by **rstreefland**: https://github.com/rstreefland/tmnf-wasm . He did all the hard work: the x86 core, the x86 to JS translator and the Windows side. This repo takes that work out of the browser and into a native app.

The game itself is not in this repo. The user owns TrackMania Nations Forever on Steam and supplies their own TmForever.exe and game files at runtime. No Steam content is committed here.

Status: step 12.1 — the game screen Log panel shows the full launch log again: the version line, `[startup]` import and Win32 call lines, the `[game] stop` line with reason/eip/fault details, the last 20 calls, the missing summary and `[metal]` lines, kept in memory after the run, with Copy and Export (share sheet) buttons. 0.12.0: D3D9 and DirectInput8 COM objects put the real vtable pointer at offset 0, so the game's `[obj]` vtable load and `call [vtable + slot]` reach our HLE stubs instead of a magic number; `IDirect3D9` methods are wired with their real signatures and log each call; a `[game] stop` fault logs the fault kind (`fetch`, `data`, `div0`), the touched address, the registers and the 16 code bytes at EIP. Earlier: WINMM timing, `DDRAW.DLL!DirectDrawCreateEx` (real 4-arg signature) and `DirectDrawCreate` returning `0x80004005` with `*lplpDD=0` to fall back to Direct3D 9, path mapping, window creation and the message loop; file calls resolve under the app-private Game folder with case-insensitive component lookups and `\` separators; Win32 threads, the JIT hook, OpenAL, DirectInput8, the non-blocking message loop and the D3D9/Metal draw path are in the app; architecture in `ARCHITECTURE.md` (see issue #1).
