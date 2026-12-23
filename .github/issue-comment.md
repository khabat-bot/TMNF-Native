**0.11.0 complete.** Commit `046f393` on `main`. **Build unsigned IPA** passed (job 158379070083). Version is **0.11.0 (15)**.

What changed:
- **WINMM.** `timeGetDevCaps` is wired for real (2 stdcall args; writes `wPeriodMin=1`, `wPeriodMax=1000000` into the TIMECAPS buffer and returns `TIMERR_NOERROR=0`). `timeBeginPeriod` and `timeEndPeriod` take their 1 arg and return 0. `timeGetTime` is unchanged.
- **DDRAW.** `ddraw.dll!DirectDrawCreateEx` and `DirectDrawCreate` are now real entries in the Win32 table. `DirectDrawCreateEx` takes its real 4 stdcall args (`GUID *lpGUID, void **lplpDD, REFIID iid, IUnknown *pUnkOuter`; Windows' ddraw.h signature) and `DirectDrawCreate` its 3; both write `*lplpDD = 0` and return `0x80004005` (`E_FAIL` / `DDERR_GENERIC`), logging:
```
DDRAW DirectDrawCreateEx -> HRESULT 0x80004005 (no DirectDraw object; fallback to D3D9)
```
The game should now see failure and fall back to Direct3D 9 instead of getting a garbage null interface with `S_OK`.
- **Path mapping.** `fs_normalize_winpath` now strips nested `TMNFNative/Game/`, `TrackMania Nations Forever/`, `Users/Player/Documents/`, `TmForever/`, and `TrackMania/` as prefixes, so `C:\TrackMania\Nadeo.ini`, `C:\Users\Player\Documents\TrackMania\Nadeo.ini`, and doubled container paths all resolve to `<game_root>/Nadeo.ini`; `C:\Users\Player\Documents` and `C:\Users\Player\Documents\TmForever` map to the Game root directory. Case-insensitive lookup still applies to every component. The filesystem test now also checks `nadeo=1`, `doubled=1`, `docs_dir=1`.
- **Unknown Win32 stubs.** A missing call now logs a loud warning, uses the stub-table `nargs` when known and a guessed `nargs=4` for an unknown stdcall, pops that many args, and returns a failure code where it looks like an HRESULT/registry call (`Reg*` -> 2, `Direct*`/`D3D*`/COM init/`ddraw.dll`/`d3d9.dll`/`ole32.dll` -> `0x80004005`, otherwise 0), e.g.:
```
WARNING missing Win32 call: FOO.dll!Bar args=(...) -> stdcall-guessed stub nargs=4 (guessed) ret=0x80004005
```
- `PeekMessageA/W` still returns 0 immediately when empty (`PM_REMOVE`), verified by the 1000-iteration loop test.

What the simulator tests printed:
```
Win32 compat self-test PASS: timeGetDevCaps=0/1/1000000 timeBeginPeriod=0 timeEndPeriod=0 DirectDrawCreateEx=0x80004005 out_ex=0 DirectDrawCreate=0x80004005 out_dd=0
Win32 fs self-test PASS: ... nadeo=1 doubled=1 docs_dir=1
```
All earlier tests (threads, JIT hook, OpenAL, DirectInput8, message loop, D3D9/Metal, FLS, PE, startup, core) are green.

What the next phone log needs to show: the `eip` where the new run stops, the last log lines, whether `DirectDrawCreateEx` failure makes the game fall back to D3D9, and where `Nadeo.ini`/`GetFileAttributesW` resolve now.

Next (going on without waiting): wire `StartupBridge` to actually run the game entry after the startup/CRT path, then the window (`RegisterClassExW`, `CreateWindowExW`, message loop) so D3D9 device creation is reached.
