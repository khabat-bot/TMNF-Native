**Step B complete (0.8.1).** FLS fix and diagnostics are on `main` in commit `089f58f`. **Build unsigned IPA** passed (job 158327150819). Version is **0.8.1 (12)**.

What changed:
- `FlsAlloc`/`FlsGetValue`/`FlsSetValue`/`FlsFree` have a separate 1024-slot index space from TLS; `FlsGetValue` returns the stored `FlsSetValue` value; `FlsFree` clears it.
- `last 20 calls:` entries now include `ret=0x...` plus API name and arguments.
- Loop guard counts repeats per caller EIP (same proc name from the same EIP).
- `GetProcAddress` logs the looked-up name once for pointers `0x00B2C200`, `0x00B2C1F0`, and `0x00B2C210`.
- Simulator FLS test calls `FlsGetValue` twice in a row and printed:
```
Fls self-test PASS: FlsAlloc=0 FlsSetValue=1 FlsGetValue=0x06003A40 FlsGetValue(again)=0x06003A40 FlsGetValue(after TlsSetValue)=0x06003A40 FlsFree=1 FlsGetValue(after free)=0x00000000
```
- 0.8.1 still needs an iPhone startup log to confirm the game CRT retry loop is gone; the simulator test proves the handler semantics. Next: Step C (0.9.0: OpenAL/DirectInput8 routing and message loop).
