FLS is fixed on `main` in commit `19b1c55`. **Build unsigned IPA** passed (job 158319017609). Version is now **0.8.1 (12)**.

**What changed**
- `FlsAlloc` / `FlsGetValue` / `FlsSetValue` / `FlsFree` now use their own 1024-slot index space, separate from `TlsAlloc`/`TlsGetValue`. `FlsGetValue(i)` returns the value stored by `FlsSetValue(i, v)` for the current thread, and `FlsFree(i)` clears both the slot and its value. This is the fix for the CRT retry loop at `GetProcAddress(DecodePointer) x64`.
- Every line in `last 20 calls:` now ends with `ret=0x...` (and already includes the API name and arguments), so a repeating `FlsGetValue(0)` will show whether it returned `0x06003A40` or `0x00000000`.
- The simulator FLS test needs no phone and printed:
```
Fls self-test PASS: FlsAlloc=0 FlsSetValue=1 FlsGetValue=0x06003A40 FlsGetValue(after TlsSetValue)=0x06003A40 FlsFree=1 FlsGetValue(after free)=0x00000000
```
It proves FLS round-trips, stays separate from TLS, and clears on free.

**What should change in your log**
Import/startup should now get past the `GetProcAddress(DecodePointer) x64` loop; the last 20 calls will show `FlsGetValue ... ret=0x06003A40` after the `FlsSetValue(0, 0x06003A40)` call instead of `ret=0x00000000`. The `missing D3D9 method summary` stays in place.

**Still needs an iPhone startup log**
The simulator FLS test covers the handler semantics, but only the real game's CRT startup can confirm the retry loop is gone. So 0.8.1 still needs an iPhone startup log (and it is the only build that does; the 0.8.0 draw path is already proven by its synthetic test).
