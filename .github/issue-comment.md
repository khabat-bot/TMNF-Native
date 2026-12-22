Loop fixes are on `main` in commit `3a595d7`. **Build unsigned IPA** passed (job 158060744504). Version is now **0.7.0 (10)**.

**What changed**
- **GetProcAddress log flood stopped**: `import resolved (GetProcAddress): ...` is logged once per resolved name (tracked on the cached import); later lookups return the same thunk without another line.
- **Loop guard**: each `GetProcAddress` proc name is counted. On the 64th lookup of the same name the app logs `Startup loop detected: GetProcAddress(<name>) x64 at eip=0x<caller> (thunk ..., hmod ..., proc ...)`, prints the last 20 calls and the missing-call summary, then stops the CPU cleanly at the caller return address instead of running to the time cap. The 15 s cap is still there for any other stall, and the startup log is trimmed with a reserved tail so the time-cap line, missing-call summary and final `Startup ...` line are always written.
- **EncodePointer / DecodePointer**: they now XOR with a non-zero per-run cookie, so `EncodePointer(0)` returns a non-zero encoded pointer (like Windows) and `DecodePointer` reverses it. In the 0.6.0 log `Win32 call #24 ... EncodePointer args=(0x00000000) eax=0x01800D20`, that `eax` was the **incoming** register (the CRT had the thunk pointer in `eax` from `GetProcAddress` and called it through `eax`), not the return value. The new line format is `Win32 call ... args=(...) ret=0x... (in_eax=0x...)`, so the actual return is visible.
- **Memory**: the Win32 heap was only about 15 MB and started below the wasm thunk/state layout. Guest memory is now 256 MB (falls back to 128/64/32 MB if allocation fails) and the Win32 heap is at `0x06000000`–`0x0F000000` (144 MB), matching the wasm layout with the 64 MB slab arena at `0x02000000`–`0x06000000`. If the repeated EncodePointer/DecodePointer lookups were an allocation loop after heap exhaustion, there is now much more room.

**What you should see**
Install **0.7.0 (10)** and open the app with `TmForever.exe` already in `Game/`. The log should be small: each `import resolved (GetProcAddress)` line appears once. Then one of:
- the game continues to `d3d9.dll!Direct3DCreate9`, `D3D9 CreateDevice`, `D3D9 Present` / `Metal Present` or `D3D9 unsupported IDirect3DDevice9 method slot N`; or
- `Startup loop detected: GetProcAddress(...) x64 at eip=0x...`, followed by `last 20 calls:`, `missing Win32 call summary ...` and `Startup PASS ... stop=2`; or
- `Startup time cap reached (15s)` with the summary below it.

The summary and final `Startup ...` line should always be present now. Paste the new log here; it will show the exact loop EIP and the API calls around it.

The 530 MB installer is still not in CI, so this needs your iPhone check.
