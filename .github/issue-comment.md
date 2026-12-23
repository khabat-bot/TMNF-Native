**JIT-ready hook added.** Commit `fb0440f` on `main`. **Build unsigned IPA** passed (job 158359670384). Version stays **0.10.0 (14)**.

What changed:
- `x86_core.h` / `x86_core.c` now expose an optional arm64 JIT hook: `x86_set_jit_hook(context, execute, clear)` installs callbacks with the shared `CpuState`, and `jit_try_exec_d` calls the execute hook at block entry and branch/call targets. Returning 1 means the hook executed the block; returning 0 (the current interpreter fallback) keeps the existing interpreter path. `x86_jit_clear()` notifies the hook's clear callback.
- `AppTests/JitHookTests.swift` runs a tiny x86 blob through the interpreter with a probe hook installed: the hook is called at `0x00401000`, returns 0 so the interpreter runs `mov eax, 0x5A5A; hlt`, and the clear callback fires once when the hook is cleared.

What the simulator test printed:
```
JIT hook self-test PASS: execute_calls=1 last_eip=0x00401000 clear_calls=1 eax=0x00005A5A stop=3
```
All earlier tests (threads, file system, OpenAL, DirectInput8, message loop, D3D9/Metal, FLS, PE, startup, core) are still green.

This is the hook point only; the actual arm64 code generator still needs to be added behind it and needs the phone (StikDebug-attached W^X pages) to run compiled blocks. Next: Steam presence.
