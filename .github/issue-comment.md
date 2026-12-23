**0.12.0 complete.** Commit `4e602be` on `main`. **Build unsigned IPA** passed (job 158399957145). Version is **0.12.0 (16)**.

What changed:
- **COM vtable layout fixed (the `0x0043B9DC` stop).** D3D9 and DirectInput8 COM objects had `D3D9_MAGIC`/`DINPUT_MAGIC` at offset 0 and the vtable pointer at +8/+12. A COM caller loads the vtable from `[obj]` (offset 0) and calls `[vtable + slot*4]`, so right after `Direct3DCreate9` the game loaded `0x44334439` as the vtable address and faulted on the first method call. Now offset 0 is the real vtable (`D3D9_VTABLE`, `D3D9_DEV_VTABLE`, `DINPUT_VTABLE`, `DINPUT_DEV_VTABLE`), the magic is at +4, the type at +8, and resource objects (`d3d9_init_res_obj`) use the same layout. All magic/type checks in `tmnf_d3d9_dispatch_hle`, `d3d9_dispatch_impl`, `d3d9_resource_dispatch`, `d3d9_extra_resource_dispatch`, `tmnf_dinput8_dispatch_hle` and the device dispatcher read the new offsets. Every vtable slot points to a real guest stub (`0F 3F <id> C3`).
- **IDirect3D9 methods.** `QueryInterface` logs riid + returned this, `AddRef`, `Release`, `GetAdapterIdentifier` (clears the 1100-byte `D3DADAPTER_IDENTIFIER9`), `GetAdapterModeCount` (returns 1), `EnumAdapterModes` now reads its real 4 args (`adapter, format, mode, pMode`), writes 800x600@60 with the requested format for mode 0, returns `D3DERR_INVALIDCALL` (0x8876086C) for other modes, and pops 4 args; `GetAdapterDisplayMode` writes 800x600@60 X8R8G8B8; `GetDeviceCaps` fills `D3DCAPS9`; `CreateDevice` (reads pPresentationParameters at arg 5, returns the device at arg 6) is logged. `CheckDeviceType`, `CheckDeviceFormat`, `CheckDeviceMultiSampleType`, `CheckDepthStencilMatch`, `CheckDeviceFormatConversion` and `GetAdapterMonitor` also log now.
- **Fault diagnostics.** `x86_core.h` adds `fault_kind` at the end of `CpuState` (`FAULT_FETCH`, `FAULT_DATA`, `FAULT_DIV0`); `check_addr` marks data faults, the EIP bounds check marks fetch faults, and the divide-by-zero spots mark div0. A fault stop now logs `[game] stop: stop=4 (fault) eip=0x... fault_kind=... fault_addr=0x... instructions=...`, then `[game] regs: eax=... ebx=... ecx=... edx=... esp=... ebp=... esi=... edi=... eflags=...`, then `[game] code at eip=0x...: <16 bytes>`. Non-fault stops keep the existing line.
- **Self-test contracts.** The D3D9 self-test now also checks `[D3D9_OBJ] == D3D9_VTABLE`, `[D3D9_VTABLE] == D3D9_STUB_BASE`, the device object/vtable, and that the stub bytes are `0F 3F 80 C3`; it logs `vtable=ok|bad` and fails if bad. The DInput8 self-test does the same for the DirectInput8 and device objects (`vtable=ok`).
- **0.12.0 brief checks:** the DirectDraw path is not dereferenced — the 0.11.0 phone log shows `DirectDrawCreateEx` returning `0x80004005` and the game still calling `Direct3DCreate9` next. `DirectDrawCreateEx` pops 4 args, matching Windows' `ddraw.h` (`HRESULT DirectDrawCreateEx(GUID*, void**, REFIID, IUnknown*)`) and the browser port's `web-ios-hooks.patch` (`mem.retStdcall(0, 4)`); the stack stayed balanced through to the next import call.

What the simulator tests printed (asserted lines):
```
D3D9 synthetic draw PASS: centre(32,32)=(0,255,0,255) tri(6,32)=(255,0,0,255) bg(56,56)=(0,0,255,255) ... vtable=ok
DInput8 self-test PASS: ... mouse_buttons=0x80,0x00,0x80 lX=12 lY=-5 second_lX=0 pointer=0.25,0.75 released_A=0x00 ... vtable=ok
```
All earlier tests (OpenAL, threads, JIT hook, FLS, PE, startup, Win32 compat/fs/loop, core, audio, renderer) are still green.

What the next phone log needs to show:
```
[game] start: entry=0x... image=0x... sections=... imports=...
D3D9 IDirect3D9::GetAdapterModeCount(adapter=0, format=...)
D3D9 IDirect3D9::EnumAdapterModes(adapter=0, format=..., mode=0) -> 800x600@60
D3D9 IDirect3D9::GetAdapterDisplayMode(adapter=0) -> 800x600@60
D3D9 IDirect3D9::GetDeviceCaps(adapter=0, type=1) -> caps 0x...
D3D9 CreateDevice(800x600) -> IDirect3DDevice9 0x000A1440
```
or, if anything still faults, the fault kind/address/registers/code bytes (those bytes can be matched against the exe at the RVA) and the last 10 calls from the last-20 list, plus the new stop `eip`.

Next (going on without waiting): with the COM calls reaching the stubs, wire the next `IDirect3DDevice9` calls the game makes after `CreateDevice`, and keep `PeekMessageA/W` returning 0 when empty and `missing=0` at 0.13.0.
