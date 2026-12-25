# x86 core and arm64 JIT

`App/Core/` holds the native x86-32 CPU core (interpreter, memory, x87/SSE state, HLE hook) and the arm64 block JIT (`x86_jit_arm64.c/.h`). This README covers how the JIT hooks into the interpreter, how its generated code and memory work, and how to test, debug and extend it.

## Files

- `x86_core.c/.h` — interpreter loop, `CpuState`, `x86_run`, and the JIT hook contract (`x86_set_jit_hook`, `x86_jit_execute_hook`, `x86_jit_clear_hook`, `x86_jit_clear`). `x86_init` installs the default JIT hook.
- `x86_jit_rt.h` — hook interface and hotness thresholds (`HOT_THRESHOLD` 16, `OSR_THRESHOLD` 256).
- `x86_jit_arm64.c/.h` — the block JIT: decoder/translator, arm64 emitter, code cache, platform executable memory, dispatcher, self-test/bench/fuzz helpers.
- `x86_mem.h`, `x86_fpu.h`, `x86_sse.h`, `x86_hle.h` — guest memory checks, x87/SSE state and HLE op table. The JIT mirrors `check_addr()` from `x86_mem.h` in `em_check()`.
- `TMNFCore.c`, `TMNFWin32.c`, ... — PE loader, startup and frame runner, Win32/D3D9/D3DX/audio HLE.
- `Tests/JitHost/` — off-device aarch64 host harness (freestanding; cross gcc + qemu-user) running the same self-test, bench and differential fuzz.
- `AppTests/JitArm64Tests.swift`, `AppTests/JitDiagnosticsTests.swift` — simulator/device tests and diagnostics UI helpers.

## How the hook works

- `x86_init` calls `x86_jit_arm64_install_default()`. If executable memory is available, the default hook is installed; if not (compiled out on non-arm64, or no JIT permission) the hook is never installed and the interpreter runs unchanged.
- The interpreter calls the hook at basic-block entries (`try_recomp_t` in `x86_core.c`, after `HOT_THRESHOLD`/`OSR_THRESHOLD` hits at an eip) and before a frame stop or instruction budget. The hook looks up or compiles a block for `c->eip` and runs it.
- Blocks end at control transfers or before any instruction the JIT does not translate. The interpreter runs those instructions; the next branch/call re-enters the hook.
- Left to the interpreter: x87 FPU, SSE/MMX, HLE `0F 3F`, string ops, DIV/IDIV, rotates, RDTSC, CPUID, HLT, INT3, ENTER, XLAT, pushad/popad, LOOPcc, and anything the translator rejects (`translate_one` returns 0).

## Generated code and state (keep in sync when editing)

- Registers in generated code: `x19` = `CpuState *c`, `x20` = guest memory base, `x21` = `JitTables *`.
- Guest registers: `x22..x28` = EAX ECX EDX EBX ESP EBP ESI; EDI lives in `CpuState.gpr[7]` and is loaded/stored on use.
- Temps are `w9..w16`; `w17` is `TADDR` (the effective address, must survive until `em_store_mem`). `x18` is Apple's reserved platform register and must never be written by emitted code. `w0` carries the exit code; frame is 112 bytes saving `x19..x28`, `x29/x30`.
- Exit codes returned in `w0`: `1` fallthrough, `2` fault (`fault_addr` set, eip at the faulting instruction), `3` invalidate (flush the cache). The epilogue stores cached GPRs, adds guest instruction/tsc counts and maps FAULT/INVALIDATE in the dispatcher.
- `JitTables` (one static `g_tables`): flag tables indexed by NZCV (`mrs`), parity table, memory-limit tables `lim1..lim16` (indexed 0..4 by `size_to_idx`), self-modifying-code `page_bitmap` and the `inval_seen` flag.
- Self-modifying code: compiled guest pages are marked in `g_jit_page_bitmap`; a store into a translated page sets `inval_seen` and exits `JEXIT_INVALIDATE`, and the dispatcher flushes the cache.
- Code cache: 128 x 64 KB chunks (`JIT_CHUNK_SIZE`/`JIT_MAX_CHUNKS`) and 8192 block slots; when full the cache is flushed and chunks are reused. Code is flushed to the instruction cache (`sys_icache_invalidate` on Apple, `__builtin___clear_cache` on the host) before it is switched RX.
- Exactness: flag results come from the interpreter's tables, not approximations. A block exits to the interpreter instead of translating anything that cannot be exact.

## Executable memory per platform

- **macOS**: `MAP_JIT` + `pthread_jit_write_protect_np` when supported, otherwise `MAP_JIT`/`mprotect`.
- **iOS simulator**: plain RW `mmap` switched with `mprotect(RX/RW)`; no debugger is required, so the simulator test step runs the JIT.
- **iOS device (true device)**: StikJIT "universal" iOS 26 protocol through StikDebug: the debugger allocates and prepares each RX chunk (`mov x16, #1; brk #0xf00d`), `mach_vm_remap(copy=FALSE)` makes a writable alias of the prepared pages, then a single detach (`mov x16, #0; brk #0xf00d`). The prepared pages are verified (`0x69` marks every 16 KiB). Without an attached debugger or prepared regions the JIT reports unavailable and the interpreter runs.

## Tests and what runs where

- `AppTests/JitArm64Tests.swift`: the self-test (24 cases, each run through the interpreter and then the JIT with fresh state; compares the full `CpuState` and memory windows, including faults and SMC invalidation), the bench, hook limits (budget, frame stop, self-loop), the unavailable path and trace lines. Runs on the arm64 simulator in the CI **Run arm64 simulator self-test** step. On the arm64 simulator the test asserts the JIT is available, so CI fails if the JIT silently turns off.
- `Tests/JitHost/run.sh [toolchain-dir]`: fetches an aarch64 cross compiler + qemu-user if missing and runs the same self-test, bench and 2000-iteration differential fuzz (`tmnf_jit_arm64_fuzz_test`). Use this when changing translation. The harness compiles `x86_core.c`, `x86_jit_arm64.c` and `Tests/JitHost/jit_host.c` with `-DX86_JIT_HOST_FREESTANDING`.
- `AppTests/JitDiagnosticsTests.swift`: diagnostics state text, startup log line and persistent log file.

## Adding or changing an instruction

1. Implement it in `translate_one()` in `x86_jit_arm64.c`, decoding exactly like the interpreter (`x86_mem.h` / `x86_core.c`). Use `em_alu`/`em_finish_alu` for flags, `em_read_rm`/`em_write_rm` for memory (they emit the bounds check and the SMC check), and `em_exit_to`/`em_exit_dyn` for control transfers (set `x->terminal = 1`).
2. Keep the widths and temps straight: 8/16-bit operations shift operands/results into the top bits (`WA`/`WB`/`WR`), `TADDR`/`w17` must survive to the store, `x18` stays untouched, only `w9..w17` are temps. If an instruction cannot be exact, return 0 so the block ends before it.
3. Add a `kTests` case with its guest code, initial state (`JitTestInit`), `steps`, `expect_jit`/`expect_inval`, so the self-test compares interpreter and JIT results.
4. For an instruction family or flag corner case, extend the fuzz generator in `tmnf_jit_arm64_fuzz_test` as well.
5. Run `sh Tests/JitHost/run.sh` (self-test + bench + fuzz) and push; the CI simulator step runs the Swift tests.

## Debugging

- **In-app**: Game menu -> Diagnostics shows `JIT: On/Off`, a persisted `Use JIT (next start)` toggle (UserDefaults key `tmnf.jit.enabled`, written when the game starts) and the recent log. The startup log line says why the JIT is off (no executable memory vs disabled).
- **Persistent log**: `PersistentLogFile` appends every startup/game/Steam/JIT line to `Documents/TMNF-Native-log.txt` as it is made (reset each launch), so a frozen or crashed run can be shared after restarting the app. JIT trace lines use the `[jit]` prefix: init steps, hook entries, compile steps, first block runs and the trace ring (capped at 400 lines). The last 64 steps stay in a ring and are dumped on a data fault, a bad next eip or an unimplemented/INT3 stop.
- **Host env vars** (tests/host only, read once with `getenv`): `JIT_VERIFY=1` runs the interpreter after every JIT block and prints `JITVERIFY` diffs; `JIT_SKIP_LO`/`JIT_SKIP_HI` (hex eips) don't JIT a range; `JIT_ONLY_LO`/`JIT_ONLY_HI` only JIT a range. Use them to bisect a guest-program difference between JIT and interpreter.
- **CI**: the simulator self-test step tees `xcodebuild` output to `build-sim/self-test.log` and, on failure, prints an excerpt at the end of the job log (`JITTEST` progress lines, `JitArm64Tests` failures, crash/restart lines). The self-test prints `JITTEST ...` progress as it runs each case through interpreter then JIT.

## Known limits

- Fault side effects: a translated faulting instruction exits with the right eip, `fault_addr` and instruction counts, but writes before the fault are applied, not rolled back like the interpreter.
- `x86_jit_arm64_self_test`/`bench`/`x86_jit_arm64_test_hook_limits` are test entry points; the app itself only calls the diagnostics/query functions.
