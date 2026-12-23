**Game entry + window wiring (still 0.11.0).** Commit `7af60af` on `main`. **Build unsigned IPA** passed (job 158382112074). Version stays **0.11.0 (15)**.

What changed:
- `App/Core/TMNFCore.c` now writes `[game] start: entry=0x... image=0x... sections=... imports=... (running the exe entry)` before the imported exe entry runs, and `[game] stop: stop=... eip=0x... instructions=...` after the startup loop. The next phone log will have explicit `[game]` lines instead of only startup/CRT lines.
- `App/Core/TMNFWin32.c`: `RegisterClassExW` now reads the real `WNDCLASSEXW` layout (`lpfnWndProc` at +8, `lpszClassName` at +40), sets `g_main_wndproc` and logs `USER32 RegisterClassExW("...", wndProc=0x...)`. `CreateWindowExW` and `CreateWindowExA` store the window style/title, log `USER32 CreateWindowExW("class", "title", style=0x...) -> hwnd=0x00100001`, and return that main HWND. The previously wired non-blocking `PeekMessageA/W`, `GetMessageA/W`, `DispatchMessageA/W`, timers, `Sleep` and waits form the message loop around it.
- This connects the exe entry that the startup runner already executes to window creation and the message pump, so after the 0.11.0 DirectDraw fallback and path fixes the next run can reach Direct3D 9 device creation and log where it stops.

What the next phone log needs to show: the `[game] start` line, `USER32 RegisterClassExW` / `CreateWindowExW` lines, whether Direct3D 9 `Direct3DCreate9`/device creation/Present is reached, and the new stop `eip`/last log lines.
