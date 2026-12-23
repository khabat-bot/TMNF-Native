**Step E complete (Win32 threads).** Commit `0cc6ed4` on `main`. **Build unsigned IPA** passed (job 158357331335). Version stays **0.10.0 (14)**.

What changed:
- **Cooperative threads.** `App/Core/TMNFWin32.c` now keeps a main context plus up to seven worker contexts (`WinThread` with its own `CpuState` and guest stack). `CreateThread` builds a fresh CPU state, puts the `ThreadProc` parameter and an internal `ThreadExit` return thunk on the new stack, honours `CREATE_SUSPENDED`, returns a thread handle and thread id. `SuspendThread`/`ResumeThread` keep suspend counts; `TerminateThread` and `ExitThread` end a thread and wake waiters. `GetExitCodeThread` reports `STILL_ACTIVE` (259) while a thread runs and the returned exit code after it exits; `GetCurrentThreadId` reports the current context's id.
- **Scheduling.** `WaitForSingleObject`/`WaitForSingleObjectEx` on a thread handle mark the calling context waiting, switch to the target or another ready context, and resume the caller with `WAIT_OBJECT_0` when the target exits. `Sleep`/`SleepEx` yield to other ready contexts. The internal `ThreadExit` thunk records the worker's return value, wakes waiters and switches back to the next ready context. Threads share the single TEB/TLS/FLS for now, and switching is cooperative at Win32 wait/sleep calls rather than preemptive.
- **Test.** `AppTests/Win32ThreadTests.swift` runs a synthetic two-context x86 program through the interpreter. The main blob creates a suspended worker, snapshots the worker marker (still zero), reads `GetExitCodeThread` (259), calls `ResumeThread` (returns 1), blocks in `WaitForSingleObject` (switches into the worker), the worker writes `0x12345678` to guest memory and returns 2 through `ThreadExit`, main resumes, reads the exit code (2) and halts with `eax=0x600D`.

What the simulator tests printed:
```
Win32 thread self-test PASS: marker=0x12345678 before_marker=0x00000000 before_code=259 after_code=2 wait_ret=0 resume_ret=1 eax=0x0000600D stop=3 tid=1005
```
All earlier tests (file system round-trip, OpenAL routing, DirectInput8 state, 1000-iteration message loop, D3D9/Metal draw, FLS, PE, startup, core) are still green.

Still needs the phone: the real exe's own threads need an iPhone runtime log to see which threads it creates and whether cooperative switching at wait/sleep calls is enough. If the game relies on per-thread TEB/TLS/FLS or a worker that spins without calling Win32 wait APIs, that is the next thread work. Next in order: the JIT-ready hook, then Steam presence.
