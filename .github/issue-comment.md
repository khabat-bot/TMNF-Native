Step 7 is on `main` in commit `28592f9`. **Build unsigned IPA** passed (job 158049949484). Version is now **0.6.0 (9)**.

**What changed**
- Ported the Windows call layer toward the `tmnf-wasm` runtime in C: `EncodePointer` / `DecodePointer`, `GetStringTypeW/A`, `LCMapStringW/A`, `CompareStringW/A`, `lstr*`, file finding (`FindFirstFileW/A`, `FindNextFileW/A`), `GetFileAttributesEx`, `GetPrivateProfileStringA` (parses `Nadeo.ini`), `GetUserNameW`, CryptoAPI `CryptGenRandom` / `SystemFunction036`, `CommandLineToArgvW`, registry/version/shell/COM/GDI default stubs, OpenAL32 cdecl defaults and a native `DirectInput8Create` object that returns keyboard/mouse devices.
- Name lookup is case-insensitive for both DLL and function names, so `kernel32.dll!EncodePointer` matches the import table's `KERNEL32.dll`.
- A missing call no longer stops the CPU. It is logged (`missing Win32 call: ... -> stdcall stub nargs=N ret=0`), counted, recorded in a summary of distinct missing calls, and returns a safe `0` with the right stdcall/​cdecl stack cleanup (argument counts are in a stub table). A synthetic import test now continues past its missing call too.
- Added a frame runner: up to 150M instructions or 15 seconds of startup per import, 2M-instruction batches, handling thunk yields, `Sleep`/`WaitForSingleObject`/timers/message pump defaults, and stopping cleanly when `D3D9 Present` asks for a frame yield.
- `Direct3DCreate9` and `CreateDevice` are wired; `D3D9 Present` now commits a real 800×600 Metal render pass (`tmnf_metal_present_frame`) and logs it; `DrawPrimitive` and unsupported device methods still stop with the exact slot name instead of faking success.
- TEB/PEB fields are initialized (`FS:[0x18]`, `FS:[0x30]`, PEB `ImageBaseAddress`, OS version, heap handle) for CRT and SEH code.

**What you should see**
Install **0.6.0 (9)** and open the app with `TmForever.exe` already in `Game/` (it now runs the imported exe at launch; importing the setup again does the same after unpack). The log should no longer stop at `EncodePointer`. It should show `missing Win32 call: ...` lines only for truly unported functions, then `d3d9.dll!Direct3DCreate9(sdk=...) -> object ...`, `D3D9 CreateDevice(...)`, and one of:
- `D3D9 Present #1` followed by `D3D9 Present -> Metal present: Metal Present: frame 1 committed ...` and `Startup first frame reached: D3D9 Present requested a frame yield` — the game reached the first Metal Present; or
- `D3D9 unsupported IDirect3DDevice9 method slot N args=(...)` / `D3D9 DrawPrimitive (Metal draw path pending)` — the log names the exact call that still blocks it; or
- `Startup time cap reached (15s)` with `last 20 calls:` showing the loop it is waiting in.

The log now also ends with `missing Win32 call summary (N calls, D distinct, safe defaults returned):` listing every missing function and its count. Paste the log here; the next step is whichever blocking call it names.

The 530 MB installer is not in CI, so the real run still needs your iPhone check.
