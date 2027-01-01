# Status history (moved from README.md)

Round-by-round development log kept from the old README. Current app version: 0.16.77 (build 107). New work
should append an entry here instead of growing the human README.

## Entries

### step 16.77

Performance pass over the hottest paths without changing behaviour. The arm64 JIT now emits SSE
arithmetic, compare, square-root, reciprocal and conversion instructions inline (ADD/MUL/SUB/DIV, MIN/MAX
with exact NaN and signed-zero semantics, SQRT, RCP/RSQRT, UCOMISS/UCOMISD/COMISS/COMISD, CVTPS2PD/CVTPD2PS/
CVTSS2SD/CVTSD2SS, CVTDQ2PS/CVTTPS2DQ, plus memory-source AND/ANDN/OR/XOR PS/PD) instead of calling the
C SSE helper, and translates PUSHAD/POPAD, XLAT, LOOPNE/LOOPE/LOOP/JECXZ and RDTSC directly; the direct
block-chain table is doubled to 32768 entries to cut collisions. The global JIT self-test gains four
interpreter-vs-JIT cases (`sse-arith`, `sse-minmax-cmp`, `sse-convert`, `legacy-ops`).

`App/Core/TMNFD3D9.c` builds a fixed-function vertex fetch plan once per draw and, when all attributes fit
in one stream with no texture-coordinate generation or texture matrix, fetches vertices with a single bounds
check and direct host loads instead of per-attribute guest checks; Present pacing uses `mach_wait_until` on
Apple platforms for lower wake-up overshoot. `App/Core/TMNFMetalRenderer.m` caches compiled MSL shader
libraries/functions by source hash across pipeline states, caches the encoder's pipeline, depth-stencil,
viewport, scissor, blend, texture, sampler, constant and fixed-pixel state within each pass to skip redundant
Metal calls, and builds texture mip chains with the GPU blit encoder (with a CPU box-filter fallback).

### step 16.76

Audio diagnostics and output protection for the loud, fan/jet-like sound heard on some map parts after 0.16.75.
Changing `AL_LOOPING` on a playing single-buffer source no longer restarts the clip: turning looping on keeps the
running pass and loops the full clip from its end, and turning looping off plays only the remaining tail of the
current pass once (`backend_single_buffer_tail` via `playerTimeForNodeTime:`), then reports finished — before,
0.16.74 rescheduled the whole buffer from the start, so ending a loop replayed the entire sound (a loud whoosh in
full). The AVAudioEngine main mixer now has a level tap (`TMNFAudioBackend.m`) that measures the mixed output peak,
RMS and clipped sample count on the render thread into atomics; every 60-frame game log report writes an
`[audio] mix peak=.. rms=.. clip=.. play=..` line with the loudest four playing sources, showing each source's
sound file, requested AL_GAIN/AL_PITCH next to the applied backend volume/varispeed rate, loop flag, queue count
and first non-zero 3D position (`tmnf_audio_log_mix_snapshot` in `TMNFAudioObjects.c`, called from
`TMNFCore.c`). The line is written every report when the mix clips or reaches 0.9, otherwise every other report.
A `kAudioUnitSubType_PeakLimiter` effect is inserted between the main mixer and the output node when it can be
created and connected, so summed full-scale sources (engine, tyres, surface, wind, whoosh, boosters) cannot clip
the output into a distorted burst; the engine start log says `limiter=on|off`. `alSource3f(AL_POSITION)` logs
the first non-zero position of each source and source start/stop/position logs keep 1200 events instead of 400,
so a stuck or loud loop is visible in the exported log. Version 0.16.76 (106).

### step 16.75

Fix for the loud sound on some map parts that remained after 0.16.74: a source retriggered by the game in the
same frame (`alSourceStop` immediately followed by `alSourcePlay`, e.g. surface loops, gear changes, impacts,
whooshes) played its new sound at full volume. The stop queues a release task that cleared the source's
pending gain/pitch/pan, and because the release task runs after the play call already stored the new sound's
values, the reused voice kept its default volume 1.0; the front-end's cached `backendVolume` then matched the
game's repeated `AL_GAIN` value and skipped resending it, so the sound stayed loud for its whole length.
Play now carries the start volume/pitch/pan into the backend work task and a stop no longer clears pending
params (only source destruction does); `tmnf_audio_retrigger_param_self_test` and
`AudioSelfTestTests.testRapidStopPlayKeepsSourceParams` cover rapid stop/play. Version 0.16.75 (105).

### step 16.74

More audio fixes for the loud sound heard on some map parts. The pre-warmed voice pool is now 96 chains
(up from 48, idle pool max 128): TMNF allocates 75 OpenAL sources at startup, and when a race section
needed more than 48 voices at once the backend created a new chain with a live node attach, which stops
and restarts the whole AVAudioEngine (a loud glitch across every playing sound). With the pool covering
the game's sources the graph no longer changes during a race. A static single-buffer source now
reschedules its buffer when `AL_LOOPING` changes while it is playing (`scheduleSingleBuffer:source:sourceId:generation:looping:`
with a per-schedule token so an old completion cannot stop the new playback), so a surface or ambient loop
switched off/on mid-play behaves correctly instead of looping forever or stopping early. Source start log
lines now include the sound file name (`tmnf_win32_last_read_sound` / `tmnf_audio_set_buffer_name`) so a
log shows which sound is playing at a loud spot. The simulator keeps a smaller pool (16 pre-warmed, idle
max 32) because its audio graph is slow to build and the self-test restarts the backend several times.
Version 0.16.74 (104).

### step 16.73

Audio fixes for the loud, distorted sound heard on some map parts. Streamed queued sources (the game's Ogg
Vorbis music/ambient streamer keeps four 0.25 s buffers queued and appends a new one as each finishes) no
longer repeat every appended chunk or the initial round on top of the stream when `AL_LOOPING` is set: the
backend now counts scheduled buffers, plays appended buffers once in order, keeps a looping stream alive while
it waits for the next buffer, and only replays the fixed round for a non-streamed looping queue
(`scheduleQueuedBuffer:source:sourceId:generation:`). `alSourcei(AL_LOOPING)` on a playing queued source now
updates the backend loop flag (`tmnf_audio_backend_set_looping`). The AVAudioEngine main mixer runs at 0.7
output volume (the browser port's master gain) so full-scale engine/tyre/ambient/music sources have headroom
instead of clipping into a loud burst. Non-finite `AL_GAIN`, `AL_PITCH`, source/listener positions and related
floats are ignored like the browser port's `Number.isFinite` guard, and the attenuation/volume/pitch math
clamps NaN instead of letting `fminf`/`fmaxf` turn it into full volume. `tmnf_audio_source_param_self_test`
and `AudioSelfTestTests.testNonFiniteSourceParamsAreIgnoredAndLoopingCanToggle` cover the parameter guards and
looping toggle.

### step 16.72

The launcher now shows the real Windows launcher window instead of a native iOS form. `App/Screen/LauncherWindowLayout.swift`
lays out the active Win32 dialog from its real 96-dpi dialog pixels (title bar, border, client area, tab headers and
clipped child property pages, child pages placed at the tab pane origin) and hit-tests taps against the rendered
controls. `App/Screen/LauncherWindowRenderer.swift` draws the classic window with CoreGraphics: blue gradient title bar
with close button, `#F0F0F0` dialog face, the launcher's own bitmap image, static labels with their real alignments,
raised/sunken buttons (default button frame), check boxes, edits (password bullets, focus caret), combo boxes, trackbars,
progress bars, tabs and property pages. `App/Screen/LauncherDialogView.swift` shows that rendered window, scales it to
fit, opens a classic Windows combo popup for combo boxes, drags trackbars, and forwards taps/values to the existing
`tmnf_win32_ui_click/select/set_text/set_track` calls. Editing an edit control shows a compact input bar above the
window with a Done button; Return and tapping anywhere outside the edit also dismiss the keyboard, and the launcher
view now respects the keyboard safe area so the window stays visible above it.

`App/Core/TMNFWin32.c` converts dialog template units with the real 8pt MS Shell Dlg base units (6x13 per 4x8 dialog
units, matching Windows' MapDialogRect) instead of `x2`, exports each dialog's and control's `style`, and adds GDI
bitmap handles for the launcher's resource bitmaps: `LoadBitmapW/A` and `LoadImageW` look up the BITMAP resource and
`STM_SETIMAGE`/`STM_GETIMAGE` store it on the static control. A new `tmnf_win32_ui_image(hwnd, out, cap, &w, &h)`
returns the control's bitmap as RGBA8888, top-down (8bpp palette, 24/32bpp, 1/4bpp supported); `GameSession` decodes it
to a `CGImage` under `driverLock` and `GameScreenModel` caches the `UIImage` per control while the launcher is open.
Host harness with all 17 translations: the main dialog's image control returns the launcher's 492x203 bitmap, Configure
shows the 372x299 Configuration dialog, Save/Cancel/Play and Advanced Settings tab switching and option persistence
still work with the real coordinates, and the image test harness logs no faults.
`AppTests/LauncherWindowLayoutTests.swift` covers window sizing, title-bar close mapping, hit testing, tab page
placement/clipping, label lookup, canvas transform fit and rendering both a main and an Advanced Settings window.

### step 16.71

Starting `TmForeverLauncher.exe` no longer auto-sends Play: the launcher's main dialog now waits for the user as
a native launcher panel in the app, so graphics and other settings can be changed before the game starts.
`App/Core/TMNFWin32.c` exports the launcher's visible dialogs, controls, combo/tab item lists and state as a JSON
snapshot (`tmnf_win32_ui_available/generation/snapshot`) and sends taps/values back as Win32 messages
(`tmnf_win32_ui_click/select/set_text/set_track`); `App/Game/LauncherModel.swift` and
`App/Screen/LauncherDialogView.swift` render the snapshot as a SwiftUI form (buttons, checkboxes, combos, edits,
sliders, tabs and child property pages). `GameSession` publishes snapshots and forwards launcher actions under
`driverLock`, and runs the launcher with a small step budget and pause; `GameScreenModel`/`GameScreenView` show
the panel over the game screen. The launcher's Configuration dialog parses every translation `.mo` file inside
`WM_INITDIALOG`, so `TMNFCore.c` now exposes `tmnf_core_set_guest_call_budget` and the launcher's re-entrant
callback budget is raised to 1e9 instructions / 30s (the game keeps 50M / 2s).

The Configuration and Advanced Settings dialogs run their MFC `DoModal` loops inside `DispatchMessageW`.
`TMNFCore.c` now parks yieldable window/dialog procedure calls when `GetMessageW` finds an empty queue and resumes
them on later frame steps, keeping the nested call stack and its C++ dialog object alive across the panel; without
this the nested call spun until its budget expired and left the dialog object on an abandoned stack, so Save and
Cancel failed. `App/Core/TMNFWin32.c` also keeps combo/tab/trackbar item lists and state (including TBM_SETPOS /
TBM_SETRANGEMIN / TBM_SETRANGEMAX values, TCM messages and TCN_SELCHANGE WM_NOTIFY), maps SetWindowPos arguments
and SWP_SHOWWINDOW correctly so property pages switch, tracks the active/top-level dialog owner so GetParent on
Advanced Settings' Ok finds the Configuration dialog, and hides/closes dialogs cleanly. Host harness with all 17
translations: Configure shows the full labels, 17 languages and resolution/quality/profile combos and edits;
toggling fullscreen, selecting resolution/quality/profile and editing upload then Save updates
`Config/Default.SystemConfig.Gbx` and reopening shows the saved values; Cancel returns to the main dialog; Advanced
Settings opens, tabs switch pages (Display/Audio/Network/PeerToPeer/Game), toggling options persists after Ok and
Save; Play queues `TmForever.exe`. `AppTests/LauncherPanelTests.swift` covers snapshot decoding/form pairing and
`GameSession` launcher snapshot/action forwarding.

### step 16.70

Starting `TmForeverLauncher.exe` now hands off to `TmForever.exe` on device. The 0.16.69 log showed the
launcher reaching its Play button and logging `shell launch queued: C:\TrackMania\TmForever.exe`, then
exiting with `stop=6` (`STOP_RET_HOST` from `ExitProcess`) before its first Present. `TMNFCore.c` only
marked the frame runner ready for a pending ShellExecute launch when startup stopped with `STOP_YIELD`, so
`tmnf_game_frame_ready()` stayed 0 and `GameSession` never entered the frame loop to take the request.
`App/Core/TMNFCore.c` now marks the frame runner ready whenever startup ends passed with a launch pending,
whatever the stop reason, and logs `Startup yielded for a requested executable launch`. `App/Game/GameSession.swift`
also takes a pending launch after a startup that left no frame ready, so a guest that hands off and exits
before Present still starts the requested executable; `AppTests/GameFrameLoopTests.swift` covers that path.
Host harness: the launcher exits with `frame_ready=1` and the launch request, and `TmForever.exe` then starts
to its first D3D9 Present (`frame_ready=1`, stop=7).

### step 16.69

The launcher now reaches its Play button on device. The 0.16.68 log showed `TmForeverLauncher.exe` stopping
right after `LocalReAlloc` returned 0: MFC threw a memory exception (`RaiseException(0xE06D7363)`) and no frame
was ever presented. `App/Core/TMNFWin32.c` now implements `LocalReAlloc`/`GlobalReAlloc` (plus `LocalSize`/
`GlobalSize`/`LocalLock`/`GlobalHandle`), matches module names with or without `.dll` so MFC's
`GetModuleHandleW(L"KERNEL32")` succeeds, returns real values for `RegisterWindowMessageW/A`, `GetSysColor`
and `GetSysColorBrush`, and implements `SetWindowsHookEx`/`UnhookWindowsHookEx`/`CallNextHookEx`: a `WH_CBT`
hook receives `HCBT_CREATEWND` with a guest `CREATESTRUCT` when the dialog window is created, which MFC needs
to attach its `CWnd` (it throws when the hook cannot be installed). WinINet completion callbacks are also
pumped from `Sleep`/`SleepEx` and the wait gives a pending worker a moment, so the launcher's asynchronous
update check finishes during startup instead of spinning out the instruction budget. Verified in the host
harness: the dialog is created with 7 controls, the queued Play command dispatches `ShellExecuteExW`, which
stages `TmForever.exe`; both the "up to date" and the connection-failed update paths reach the launch request.

### step 16.68

The Start action can now run a chosen executable from the Game folder: **Menu -> Startup executable** lists
every `.exe` found there, remembers the pick (relative path in UserDefaults), and can import another `.exe`
from Files. `TmForever.exe` remains the default. The Win32 layer now reports the running exe's path and
command line through `GetModuleFileNameW`/`GetCommandLineW`, parses the PE resource directory (`FindResource`,
`LoadResource`, `LockResource`, `SizeofResource`, string tables), creates the MFC main dialog with its child
controls, dispatches its messages, and implements the launcher's missing Win32/User32/GDI/registry/shell/SHLWAPI and
Winspool imports. `ShellExecuteExW` of an `.exe` stages a launch request that `GameSession` hands to the next
startup (so `TmForeverLauncher.exe` hands off to `TmForever.exe` through its Play action); the launcher's
`/bench` probe is acknowledged without interrupting the dialog. Swift tests cover the executable choice and
the hand-off; 16.68

### step 16.67

Joining a multiplayer race no longer crashes on the game's C++ exceptions. The 0.16.66 phone log
was 1.2 MB of `RaiseException(code=0xE06D7363 flags=0x00000001)` and then the crash: `RaiseException`
and `RtlUnwind` were stubs that just returned, so the CRT's `_CxxThrowException` never reached
`__except_handler4`/`__CxxFrameHandler3` and the game fell through and faulted (host log showed
`eip=0x00520077` in `CNetConnection::TcpReceive`, which throws on connection errors and is caught by
`CNetClient::PollConnection`). `App/Core/TMNFWin32.c` now implements the Win32 x86 SEH side: walks
the `fs:[0]` chain, builds guest `EXCEPTION_RECORD`/`CONTEXT`/`DISPATCHER_CONTEXT`, calls each
handler cdecl through a return thunk, honors ContinueExecution/ContinueSearch, restores the context,
and runs `RtlUnwind` inner unwind handlers and the `targetIp` jump. Only the first log lines of each
event are kept so a repeat cannot flood the log. Host synthetic checks cover handler search,
ContinueExecution and both RtlUnwind paths; 16.67

### step 16.66

Fixes the car still turning white on parts of the map when its SM1 pixel shaders ran with fixed-function
vertex processing (`D3DVS_NULL`): D3D9 allows a pixel shader with no vertex shader, but `d3d9_prepare_draw`
only enabled the Metal shader pipeline when a vertex shader was present, so car draws fell back to the
fixed-function pixel stage and ignored the car material shaders. Draws with a pixel shader and no vertex
shader now keep the fixed-function vertex transform and texture-coordinate generation (including
camera-space reflection vectors for cube stages) and pair them with the translated pixel shader in the
Metal scene pipeline; a self-test covers the fixed-vertex pixel-shader draw; 16.66

Signing in with a Nadeo account no longer faults in the game's RSA math: the 0.16.65
phone log stopped right after the login screen at eip=0x00A350DA with eax=0xFFFFFFFF
inside OpenSSL's `_bn_mul_mont` (0x00A34ED0), where the bytes there are the upper half
of `jmp 0x00A35450` at 0x00A350D7. The arm64 JIT decoded a ModRM operand for every
SSE-supported 0F opcode, including EMMS (0F 77) which has none, so it consumed the
0xE9 of the following jump as ModRM and then decoded the rel32 bytes as instructions.
The JIT now emits EMMS through the SSE helper without decoding ModRM, and the JIT
self-test has an `emms` case that follows 0F 77 with a jump; 16.66

### step 16.65

Online play works over the internet: real Winsock 2 sockets (non-blocking TCP/UDP,
select/poll, DNS and the phone's LAN IPv4 through IP Helper), real WinINet HTTP/HTTPS
with the Win32 handle and status-callback model pumped from the game frame loop, and
mbedTLS 2.28.9 legacy TLS 1.0 for the Nadeo master servers (built by
`scripts/build_mbedtls.sh` into `NetBuild/`, cached in CI). The Winsock self-test runs
loopback TCP/UDP and DNS, and the WinINet self-test runs a loopback HTTP server with
async callbacks, header/body reads and a synchronous POST; the human docs now cover
online play and `docs/agents/network.md` holds the technical detail; 16.65

### step 16.64

Cars no longer turn white on parts of the map: SM1 pixel shaders (`ps_1_1`/`ps_1_4`) have no `dcl_cube` token, so the shader translator declared every stage sampler as `texture2d` and sampled `xy` even when the stage was bound to a cube map (the car's environment reflection). The bound stage texture now selects a cube-sampler shader variant, which declares `texturecube`, samples `xyz` and tells the Metal renderer to bind the cube map; the shader translation self-test covers the SM1 cube variant; 16.64

### step 16.63

Merged performance, graphics, storage and docs work through 0.16.63 (build 93): frame-rate log batching,
vertex caching, Metal vertex-buffer reuse and x86 JIT SSE/FCOMI support; native device-resolution rendering
with PC2 High GPU caps, anisotropic filtering, depth-stencil shadow maps and cube-map reflections,
occlusion-query lens-flare visibility with large per-frame query support, and display config reset; faster map
loading with zlib inflate HLE and inline JIT HLE calls; the Game folder moved to `Documents/TMNFNative/Game`
(visible in Files) with an automatic move from Application Support; human docs split into README/ARCHITECTURE
and `docs/agents/`; off-device vkd3d-shader HLSL probe harness in `Tests/Vkd3dShaderProbe`.

### step 16.43

Loading a challenge no longer runs out of index buffers, and it loads faster: the 0.16.42 phone log filled all
256 index buffers while loading A01 (256/256 used, 0 retired, 256 refs>0) and the 257th CreateIndexBuffer
returned E_OUTOFMEMORY, so CDx9IndexBuffer::Create faulted at 0x0097E40F reading [eax] == NULL. Both buffer
pools are now 8192 slots (vertex and index) and the whole pool table moved from 0x000A4000 to 0x00160000,
above the thread stack fallback and below the master stack, so it no longer crowds the low memory the
D3D9/DInput objects share (the D3D9 COM objects stay at 0x000A1400 / 0x000A1440 where the game modules address
them); the same log showed the slow load was almost all emulated guest code: the mipmap loop of
CPlugBitmap::ComputeMipMapLevel (per byte fild/fmul/fadd/fstp) ran one instruction at a time because the arm64
JIT left x87 to the interpreter, and every HeapAlloc/HeapFree scanned the whole free list (about 2.3 million
allocations per 200 million guest instructions). The JIT now translates the x87 FPU forms the loader uses
(fild/fist/fld/fst/fstp/fmul/fadd/fsub/fdiv/fxch/fldcw/fnstcw/fnstsw in their memory and register forms, with
the fpu_cw rounding modes; new x87-mipmap-loop differential self-test and x87 fuzz cases), its block table is
4x larger because the 8192 slots filled up during startup so no loader or mipmap code was ever translated
afterwards (startup jumps from 9% to 94% of its instructions running as native blocks, and the host harness
reaches the menu 29% faster at the same guest instruction count), and the Win32 heap keeps its free blocks in
per-size-class lists with a last-site cache for the allocation report; 16.42

The every-second stutter is addressed and the A01 load has a much larger vertex buffer pool: the 0.16.41 phone
log showed the menu music source stopping (done) and restarting every second because a backend buffer
completion stopped a queued stream while more buffers were still queued (TMNF keeps four 0.25 s buffers queued
and refills them every frame); the finish callback now stops a queued source only when every queued buffer has
been processed (audio queue finish self-test), and the fast HLE opcodes from the browser port (libvorbis
mdct_backward, memcpy/memmove/memset, crc32/md5 and BlowFish) are now installed on the guest functions so
music decoding and loading no longer run as slow emulated x86. Loading A01 filled all 512 vertex buffers
(512/512 used, 0 retired, 512 refs>0) and the 513th CreateVertexBuffer returned E_OUTOFMEMORY with a NULL out
pointer: the pool is now 2048 slots and the OpenAL string slots moved to 0xCE000 so the D3D9 object tables fit
below the thread stack fallback; 16.41

The White levels menu no longer crashes at 0x00978368: the 0.16.40 phone log got past the thumbnail and
surface loads but still faulted at the same eip in CDx9VisualKeeper::LoadStaticGeometry reading [esi] with esi
= 0 ([record+0x14] NULL). With Stadium.pak now mapped, disassembly shows +0x14 is the IDirect3DVertexBuffer9*
written by CreateVertexBuffer called from 0x97def0, which retries once after asking the game to free geometry
inside the same frame; the D3D9 HLE only reclaimed Released vertex buffers at the next Present and the pool
held just 128 slots, so the retry still got E_OUTOFMEMORY with a NULL out pointer and the game dereferenced
it. The pools are now 512 vertex and 256 index buffers (the low D3D9 object region still ends before the D3DX
buffer objects), CreateVertexBuffer and CreateIndexBuffer reclaim Released, unbound buffers at once before
failing, and a failed create logs the pool counts. New D3D9 buffer pool self-test (fill the pool, fail cleanly
with E_OUTOFMEMORY and a NULL out pointer, release and recreate the batch in the same frame, Present sweep);
16.40

Opening the White levels menu no longer crashes after the thumbnails load: the 0.16.39 phone log got past the
JPEG/surface fix (thumbnails and BgsChallengeMedal surfaces all returned S_OK) and then faulted at
eip=0x00978368 in CDx9VisualKeeper::LoadStaticGeometry reading [0x0] (a static geometry record's +0x14 was
NULL), while the log showed MapViewOfFile(stadium.pak) only mapped 65536 bytes. CreateFileMappingW refused any
file 64 MB or larger and fell back to a zeroed 64 KB mapping, but Packs\stadium.pak is over 64 MB, so the
campaign scene loaded its geometry from an empty pack; the mapping cap is now 256 MB (Win32 mapping self-test
maps a 65 MB file and checks its head and tail bytes); 16.39

Opening the White levels (Nations campaign) no longer crashes: the 0.16.38 phone log reached the menu,
selected the profile and loaded the 15 White challenge thumbnails, then D3DXLoadSurfaceFromFileInMemory
returned D3DXERR_INVALIDDATA for each one and the game faulted at 0x009663A4 reading address 0x100. Two
causes. First, the baseline JPEG decoder built its canonical Huffman tables without the per-length left shift
(code = (code + count) << 1), so the very first DC symbol decoded wrong and every JPEG returned invalid data.
Second, the D3DXLoadSurfaceFromFileInMemory handler declared 8 stdcall args instead of the real 9 (the 9th is
D3DXIMAGE_INFO *pSrcInfo), so the call popped 4 bytes too few and the game's next Release() read the wrong
stack slot (0x100) as a COM pointer; it now takes 9 args and fills pSrcInfo (D3DXLoadSurfaceFromFileA/W
likewise take 8 and fill it). The D3DX surface self-test decodes an embedded 16x16 baseline JPEG into a
surface (jpgmem, bmpinfo) and the D3DX import self-test checks the 9-arg pop (surffilemem_esp); 16.38

Selecting a profile no longer hangs in the cursor loop: the 0.16.37 phone log reached the menu after profile
creation and then stopped at frame 473, calling USER32!ShowCursor 5,846,154 times from a tight loop at
0x008FAE46..0x008FAE64 (the frame report fired every 4 seconds with presents stuck at 474). The loop hides the
cursor by calling ShowCursor(FALSE) until the returned display count is negative ((result >= 0) == wanted),
but the ShowCursor stub always returned 0, so ShowCursor(FALSE) never reached a negative count. ShowCursor now
keeps the Win32 display counter (+1 for TRUE, -1 for FALSE, clamped to -32768..32767) and returns the new
count; the compat self-test checks the counter goes 1, 0, -1, -2 and back (show_cursor); 16.37

The menu after profile creation no longer loops in the game's fid browse: the 0.16.36 phone log created the
profile and reached the menu, then filled the 479 MB heap in CSystemFids::BrowsePath again, this time on
C:\ProgramData\TmForever\Manialinks\ChallengeMusics\*.* (log: [find] long path
...ChallengeMusics\ChallengeMusics\...\Cache\ManiaCode\*.*, heap full at 0x0090C064 with 937,468 live blocks).
Cause: ProgramData\TmForever was not one of the anchored roots, so fs_normalize_winpath fell through to
module_base_name on the wildcard path and got "*.*" (the game root itself); the game made a root folder named
ChallengeMusics and its browse of that folder listed the root again, descending
ChallengeMusics\ChallengeMusics\... indefinitely. ProgramData\TmForever is now an anchored root like
Documents\TmForever (so Manialinks\ChallengeMusics is <root>/Manialinks/ChallengeMusics), and the
module_base_name fallback maps a wildcard path to <parent folder>/<wildcard> instead of "*.*" (C:\*.* still
means the root); the fs self-test checks the ProgramData folder, that a path below it does not alias onto the
root's GameData, that its "*.*" browse finds Manialinks\ChallengeMusics\deep.gbx, and the wildcard fallback
for an unknown root (pdata_dir, pdata_alias, pdata_wild, extra_wild); 16.36

Creating a profile now gets past OK: the 0.16.35 phone log showed the game's OpenSSL RAND_poll resolving
NETAPI32.DLL!NetStatisticsGet and NetApiBufferFree and calling NetStatisticsGet with its real 5 stdcall args;
there was no handler, so the missing-import stub popped 4 args (stack off by 4) and returned NERR_Success (0)
without writing the out pointer, and RAND_poll's RAND_add(outbuf, sizeof(STAT_WORKSTATION_0), 45) then copied
20 bytes from NULL in _memcpy (stop=4 eip=0x0040C868, called from _SHA1_Update inside _ssleay_rand_add);
NetStatisticsGet now has a real 5-arg handler that returns a zeroed 512-byte guest buffer (enough for
STAT_WORKSTATION_0's 216 bytes and STAT_SERVER_0's 68), NetApiBufferFree (1 arg) frees it, GetCursorInfo
(called with 1 arg later in RAND_poll) is implemented so it no longer hits the guessed 4-arg stub, and the
NETAPI32 self-test checks the return, the zeroed buffer, HeapSize before and after the free, the esp balance
and the second LanmanServer call; 16.35

Play offline no longer loops in the game's fid browse: the 0.16.34 phone log showed frame 0 stuck in
CSystemFids::BrowsePath and CFastStringInt::InternalSetCompose, composing ever longer paths (up to 1 MB
CFastString blocks) until the 479 MB heap ran out at 0x0090C064; the frame report named the loop (hot eips
0x009038D0..0x009038FF, stack 0x004317BB BrowsePath, 0x00903C3C SetCompose, 0x00403096 operator new, HeapAlloc
site 0x00407A87). Cause: fs_normalize_winpath ran its marker search and module_base_name fallback after a
known root prefix was stripped, so Documents\TmForever\Scores\*.* resolved to "*.*" (the game root itself) and
a folder under the game root whose name is not a marker aliased back to the game root, making the game recurse
Scores\Scores\Scores\... forever (a Scores folder in the root triggers it). Known prefixes (TMNFNative\Game,
the install folder, Documents\TmForever, the iOS container) now anchor the path and keep the rest as it is;
FindFirstFileW also logs the first 24 lookups with a path of 180+ characters; the fs self-test checks
Documents\TmForever\Scores maps to <root>/Scores and that a path below it does not resolve to GameData
(scores_dir, scores_alias); 16.34

Play offline frame 0 says what it runs and what holds the heap: a frame that runs longer than 5 seconds or
200M instructions now logs its sampled guest eips plus return addresses found on the guest stack, the Win32
calls of that window (counts per import) and the guest heap allocation sites of that window (guest return
address, API name, allocation count, bytes and largest request), and the heap-full log prints the top
allocation sites, so the next phone log names the loop that kept 496 MB live in 232,494 blocks in 0.16.33; the
GetFileAttributesW scan trace is bounded to 200 lines (the code dump to 24) and the startup log holds 2 MB so
those lines survive the scan trace; 16.33

Play offline has enough guest memory for the frame-0 skin/resource scan: the guest memory grows from 256 MB to
512 MB (the arm64 JIT page map covers 512 MB and GlobalMemoryStatus/Ex report the real remaining heap), giving
the Win32 heap a 479 MB window instead of 223 MB after the 0.16.32 phone log filled the 223 MB window at
cursor 0x0FEF7F00 with freeblocks=1 and faulted at 0x0090C064; heap-full logs now also print live block
count/size, allocation/free counts and bytes read, and the 0.16.32 asset FILETIME change stays; 16.32

Play offline reaches the main menu on the phone: the Win32 guest heap window grows from 144 MB to 223 MB
(0x02000000..0x0FF00000; the native core does not use the browser port's 64 MB HLE slab region, and the heap
ends 1 MB below the 256 MB guest top), and read-only installed game assets now report the browser port's fixed
2008-04-16 FILETIME so the game keeps its Config\checksum.txt skin cache valid instead of recomputing MD5 over
every skin; Win32 heap full logs now include maxfree and avail; 16.31

Play offline reaches the main menu instead of faulting on memory depletion: GetFileTime now fills every
requested FILETIME from the file's mtime (CSystemManagerFile::GetTimeWrite passes NULL, NULL, &lastWrite,
which the old handler left uninitialized, so the game kept recomputing file props/checksums), and the Win32
heap coalesces free neighbors, returns freed top blocks to the bump cursor and grows its free list past 4096
entries so the frame-0 skin/avatar scan no longer fills the 144 MB heap and crashes at 0x0090C064; 16.30

Play offline gets its flag avatars: Win32 FindFirstFileW now treats "*.*" like Windows and matches dotless
names too, so the game's browse of Skins\Avatars finds the Flags folder, ScanDiskForAvatars installs the
avatars and CGameAvatar::GetName no longer runs on the null avatar at 0x005D8060; 16.29

Play offline gets a real flag avatar and consistent no-connection answers: GetLocaleInfoW/A now return the
real en-US values (LOCALE_SABBREVCTRYNAME "USA", LOCALE_SISO3166CTRYNAME "US", LOCALE_SISO639LANGNAME "en")
instead of "en-US" for every LCTYPE, so the game finds Skins\Avatars\Flags\USA.dds and CGameAvatar::GetName no
longer runs on a null avatar; SHGetFolderPathW/A return Documents for CSIDL_PERSONAL (and the matching folder
for the other CSIDLs) so the writable profile/avatar folders resolve; GetPrivateProfileStringA also reads
top-level Nadeo.ini keys; WININET InternetAttemptConnect returns the error code 12029 with last error 12029,
and InternetConnect, HttpOpenRequest, HttpSendRequest, HttpQueryInfo, InternetQueryDataAvailable and
InternetReadFileEx all fail cleanly with 12029; WS2 gethostbyname resolves only local names (localhost/tmnf)
and returns WSAHOST_NOT_FOUND for real hosts, while TCP connect fails with WSAENETUNREACH 10051; 16.28

smooth keyboard panel drag and no key-row scrolling: the panel drag uses the global coordinate space and only
saves its position when the drag ends (KeyboardPanelDrag), so there is no jitter or offset jump; the Paste,
Tab, Enter, Backspace and Done keys share the row width equally and shrink their labels to fit, so all five
are visible at once with no sideways scrolling; 16.27

Cursor, Type and Hide live in the Menu and the key picker, not in a fixed bottom bar: the bottom
InputControlsBar is gone from the game screen, the Menu has Cursor, Type and Hide (Show controls when hidden),
and Cursor, Type and Hide are catalog keys that can be added from Edit controls as normal on-screen keys that
move, resize, fade and slide; the on-screen keyboard panel can be moved: a drag grip on the panel moves it
between the game top bar and the bottom control bar and its position is saved (default near the top, away from
the bottom edge), so Close and Done stay reachable and the panel never covers either bar; one tap opens the
keyboard, a tap outside closes it and Hide closes it; 16.26

keyboard keys match the other controls and can be added from the controls menu: the on-screen keyboard panel
uses TMNFTheme colours, corners, semibold font and 44 pt touch targets, sits between the game top bar and the
bottom control bar so it never covers either, and keeps Close, Done, a tap outside and Return to close; the
keyboard keys Paste, Tab, Enter, Backspace and Done are in the key catalog and picker (Paste and Done act on
the input layer: paste the clipboard text, close the keyboard), so any of them can be added as a custom
on-screen key that moves, resizes, fades and holds through a sliding finger; 16.25

cursor mode works as a laptop touchpad (drag moves the pointer by the finger movement in the same direction
without jumping to the finger, a tap clicks the left button at the pointer, and the pointer dot stays
visible), the play screen has a compact Cursor / Type control bar, and one quick Hide control hides the whole
control overlay (toolbar toggles, on-screen keys and pointer dot) with a single tap while the same control
restores it; hidden layers leave the view tree so they take no touches and taps still reach the game; 16.24

touch and on-screen input reaches the game: DirectInput buffered GetDeviceData events for keys, mouse buttons
and axes, EnumObjects with the game callback and GetObjectInfo; Win32 key state (GetAsyncKeyState,
GetKeyState, GetKeyboardState), the 800x600 client cursor (GetCursorPos, SetCursorPos) and queued input
messages (WM_KEYDOWN/UP, WM_CHAR, WM_MOUSEMOVE, WM_LBUTTONDOWN/UP and the other buttons); a full-screen tap
layer moves the pointer and clicks the menu item under the finger, mapping taps through the aspect-fit game
frame into the client; the bridge logs each input event and the core logs what the game reads; 16.23

report the four fixed-function texture stages and supported combiner operations to the guest instead of zero.
Check both capability queries in the multistage test. Verify menu pass selection on device; 16.22

menu background texture diagnostics and D3DX pSrcInfo: D3DXCreateTextureFromFileEx*/FromFileInMemoryEx now
fill the caller's D3DXIMAGE_INFO out pointer like the real d3dx9_30 and log the file basename they load; the
log lists every live texture at the steady frame with its size, format, refcount, retired flag and the device
stage that holds it, every SetTexture change and end-of-frame stage-0/vertex-sampler binding for presents
23..26, each small draw's stage-0/stage-1 and vertex-sampler texture names and sampler masks, and every
Release of a texture still bound to a stage plus retired texture slots with their present count; the D3DX
texture self-test checks pSrcInfo is filled; 16.21

steady-frame diagnostics for the menu background: on the frame presented as 25 the log now prints each of
draws 0..18 with its full render state (blend decoded, depth, color mask, cull, alpha test, viewport,
scissor), its bound stage textures and fixed pixel stage ops/args with the raw TCI/TTF, the screen and uv
bounds of every fixed-function draw, the world/view/projection/wvp matrices and the raw vertex positions,
texture coordinates, colours and clip positions of the small fixed-function draws, the frame's Clear line, a
4x3 grid of rendered framebuffer pixel colours, plus CreateCubeTexture and SetRenderTarget calls; 16.20

IDirect3DStateBlock9 Capture/Apply and Begin/EndStateBlock now save and restore the device state (textures,
sampler states, texture stage states, render states, vertex streams, declarations, shaders, constants,
transforms, viewport, scissor and material), with the PIXELSTATE and VERTEXSTATE block types respected and a
recorded block applying only the fields changed while recording, so the menu's 2D UI pass no longer leaves its
stage-0 icon sheet and texture stage state on the 3D background draws that follow; the log adds
CreateStateBlock/EndStateBlock lines, Capture/Apply lines with the stage-0 texture before and after,
GetTexture and GetTextureStageState lines, and state block and state query counts in the steady frame table; a
state block self-test checks Capture+Apply restores the sampled texture, render state and TSS, that a recorded
block restores its recorded texture, and that a PIXELSTATE block leaves the viewport; 16.19

D3DX_DEFAULT (0xFFFFFFFF) and D3DX_DEFAULT_NONPOW2 (0xFFFFFFFE) are now honored for Width, Height, MipLevels,
Format and Pool in D3DXCreateTextureFromFile* and D3DXCreateTexture*, so the menu background's
BackgroundLocalDayTime.tga loads instead of returning D3DERR_INVALIDCALL (0xFFFFFFFF was taken as a literal
8192+ size, and failed loads left the background quad on the stale stage-0 texture); a D3DX texture self-test
checks the default-argument call creates a 2x2 texture with a 2-level mip chain; the translated vertex shader
Metal log now prints up to 6000 bytes (the whole body) and SetTexture logs go to 400 entries with the present
count and draw index; 16.18

the fixed-function pixel stage now samples each texture stage at the vertex shader's own output oT0..oT3
(uv<stage>) when a vertex shader is active, ignoring D3DTSS_TEXCOORDINDEX as D3D9 does, so shader draws such
as the menu background quad and the dialog title sample stage i at the coordinates the shader wrote; the log
adds the translated vertex shader Metal source, a one-time steady-frame draw table (after the UI textures
load) with each stage texture's decoded pixel fingerprint, override flag, combine ops and texture coordinate
index, and the first UpdateSurface/UpdateTexture/GetRenderTargetData/StretchRect/ColorFill calls; a self-test
draws a 64x64 fullscreen quad through the menu background shader pattern and checks the sampled texels; 16.17

heap reuse no longer exposes stale bytes or reserved pages: every guest heap allocation is zeroed so a
recycled block behaves like the old fresh bump memory (the 0.16.16 menu setup read a stale pointer out of a
recycled block and faulted at 0x0096D6ED with edi=0xDC9DB242 before the first menu frame), VirtualFree
MEM_DECOMMIT keeps the block reserved and only MEM_RELEASE returns it to the free list, UnmapViewOfFile frees
only a view this emulator mapped and has not unmapped yet, and the log adds
VirtualAlloc/VirtualFree/MapViewOfFile/UnmapViewOfFile calls and D3D9 retired texture/vertex/index buffer
frees; 16.16

the guest heap reuses freed blocks: HeapFree, LocalFree, GlobalFree, VirtualFree, UnmapViewOfFile and
CloseHandle on file mappings now return blocks to a free list (and D3D9 returns every retired texture's mip
buffers, vertex/index buffers and surfaces plus D3DX texture lock failures logged), so the 144 MB heap window
is no longer exhausted by startup asset loads and the menu's background and font textures load instead of
keeping an old font atlas on the background quad and leaving text invisible; a D3D9 Clear in the middle of a
frame clears the render target instead of discarding collected draws (it is a marker that splits the Metal
frame into passes with colour and/or depth clear and load, so the planet scene stays and the 2D UI after a
depth clear draws normally); logs add each Clear with flags/colour/depth and draw count, every CreateTexture
with name/format/levels and free heap, SetTexture for stages 256..260 and a one-time menu frame draw table
(vs/ps, vertex count, blend/depth/alpha state, stage 0..2 texture name/size/format/combine and the vertex
sampler texture); 16.15

HLSL matrix uniforms (float4x4 and friends) now reserve one constant register per column/row, report matrix
class, rows, columns and register count in the CTAB, and HLSL mul(matrix, vector) / mul(vector, matrix) read
every matrix register, so shaders that declare a camera matrix no longer have later constants overwritten and
matrix transforms compute correctly; the fixed-function vertex path reads attributes from any vertex stream
and up to eight texcoord sets, transforms normals to camera space and implements D3D9 texture coordinate
generation (camera-space normal, position, reflection vector and sphere map), D3DTS_TEXTUREn matrices and
D3DTTFF count/projection flags, matching D3D9 for reflection-mapped planet textures; diagnostics add per-draw
screen/uv bounds, the first vertex shader constant registers and HLSL constant register maps to the log; 16.14

each texture mip level has its own guest buffer, pitch and surface: the game's own DDS loader locks every mip
level, and the old LockRect returned the level-0 pointer for all of them, so the smaller levels overwrote the
top of every mipmapped font atlas, icon sheet, background and planet texture;
LockRect/UnlockRect/GetLevelDesc/GetSurfaceLevel and D3DX surface loads now keep levels separate (a level > 0
no longer clobbers the texture's level-0 override), the Metal mip chain is capped by the texture's level
count, and the HLSL compiler accepts vs_1_1 plus the reflect and GetFogInvIntens helpers; 16.13

restore startup after 0.16.12: the expanded D3DCAPS9 sent the game down slow device paths (extra HLSL compiles
and a 2048x2048 D3DX mip chain) and used up the whole 150M instruction startup budget before the first
Present, so the caps are back to their 0.16.11 values while the fixed-function multi-stage drawing (all bound
stages applied, stage 0..2 TSS logs, per-draw first-frame lines, SetVertexShader/SetPixelShader lines and D3DX
texture names from the last VFS-opened image) is kept; 16.12

full D3DCAPS9 parity (MaxTextureBlendStages 8, MaxSimultaneousTextures 8, TextureOpCaps, texture
filter/address caps and VS/PS 2.0 caps), so the game sees the real multi-texture and shader limits; the
fixed-function pixel stage now applies every bound texture stage (a stage with a texture and no explicit TSS
defaults to modulate instead of being dropped, up to 4 stages); D3DX textures and surfaces created from game
memory take the last image file the VFS opened as their name, and D3D9 CreateTexture names them too; logs add
SetTextureStageState for stages 0..2, SetVertexShader/SetPixelShader changes and one line per draw index for
the first frame (vs/ps, vertex count, stage texture names/sizes/formats, TSS, blend); tests cover the caps, a
three-stage fixed pixel combine and the new log lines; 16.11

D3DX surface loads keep a full RGBA override on the surface and its texture instead of writing uncompressed
pixels into compressed texture memory, so compressed menu textures (font atlas, icons, background) decode
correctly and no longer overflow into later allocations; D3DXLoadSurfaceFromMemory/FromFile/FromSurface honour
source rect offsets, NULL rects and ColorKey and decode DXT2/DXT4/ATI2 plus the D3D9 pixel formats; texture
and surface names are tracked and each draw-state change logs the texture the game set and the one the draw
used; the texture and surface pools are 512 slots and texture-owned surfaces are reclaimed with their texture;
tests cover compressed surface loads, ColorKey, background/font stage-0 draws and stage state; 16.10

D3D9/Metal drawing parity with the browser port: rewritten shader bytecode translation (source/destination
modifiers, relative addressing, missing SM2/SM3 ops, pixel-shader colour/specular/texture-coordinate/fog
semantics, vertex outputs, alpha-test discard injection and fog uniform), the fixed-function pixel stage now
handles specular colour, all 8 texture coordinate sets, fog, alpha test and sampler state with mipmaps (a
texture's mip chain is generated and cached; address/filter/mip defaults match the browser port), and every
draw carries D3D9 depth test/write/func, cull mode, scissor rect, colour write mask, blend equation/factor,
fog and alpha test state into the Metal pass; texture decode handles A8B8G8R8/X8B8G8R8, 10:10:10:2, G16R16,
A8, L8/A8L8/L16, bump and depth formats and the texture cache invalidates on content revisions; translated
pixel shaders handle texcoords, fog and alpha test; the audio path makes repeated SourcePlay on a streaming
queue idempotent; tests cover the pixel stage, shader translation, format 32/texcoord set 1/fog/alpha-test
pixel draws and fixed-stage fog; 16.9

fix the menu background and the menu sound regression: D3D9 texture, vertex buffer and index buffer pools are
much larger (256 textures, 128 vertex buffers, 64 index buffers) and Released textures and buffers are
reclaimed after Present instead of staying in use for the whole session (a full 64-texture pool made the
menu's own background texture fail to load and left the old icon sheet on the background quad); UpdateTexture
copies texture data; the fixed-function pixel stage is tested to sample the texture bound at stage 0 for that
draw with its sampler and without a stale or higher-stage texture, and the log prints the stage-0 texture and
TSS for the first shader draws; the audio source and buffer pools are 1024 sources and 2048 buffers (the old
128 source pool made the game's alGenSources(75) after alBufferData(buffer 3, MONO16, 1024 bytes) return
hundreds of AL_OUT_OF_MEMORY errors and no menu sound started), the error is reported once per call instead of
per item and identically pending errors are logged once, ALC_MONO_SOURCES and ALC_STEREO_SOURCES report 512
and 32 sources inside the 1024 source pool, and the audio self test allocates 16 buffers, 256 and 75 sources
and checks alBufferData and alGenSources return no AL_OUT_OF_MEMORY; tests cover the stage-0 texture draw and
texture slot reclamation; 16.8

the menu shows its own background and sound is audible: TGA files (BackgroundLocalDayTime.tga) decode through
the D3DX image loader and D3DXCreateTextureFromFile* clears the output texture pointer on failure so a stale
icon sheet is no longer kept; the D3D9 fixed-function pixel stage evaluates D3D9 texture stage state (up to 4
stages, color/alpha ops and args, texture coordinate set) with per-stage texture and sampler binding and alpha
test through a Metal fragment stage; AVAudioSession uses Playback with mixWithOthers so sound plays with the
ring/silent switch on and alcGetIntegerv answers the standard ALC attributes without ALC_INVALID_ENUM; WS2_32
accept WSAEWOULDBLOCK is logged at most once every 5 seconds; tests cover fixed pixel stage stage combine,
texture/sampler binding and alpha test, TGA decode, and audio output setup; 16.7 (arm64 JIT, merged from main)

arm64 x86 JIT: hot x86 basic blocks run as native arm64 behind the interpreter's block hook (flag tables exact
against the interpreter, self-modifying code invalidation, faults, fallback to the interpreter for
untranslated instructions; the interpreter runs unchanged when JIT memory is not available). The arm64
simulator test step now really runs the JIT self-test (24 interpreter-vs-JIT cases), bench and hook-limit
tests, and on the device (StikDebug/StikJIT JIT flow) the game boots to the main menu; 16.7

the menu renders through the Metal shader pipeline and plays sound: D3D9 draws with a vertex shader translate
the compiled SM2 bytecode to Metal (the menu vs_2_0 shader samples GbxSampler from vertex texture stage 257,
vertex declaration elements map to shader input registers, vertex/fragment samplers and shader constants are
bound, and draws with a shader use the Metal shader pipeline instead of the fixed-function path; the
ShaderPipeline placeholder is gone), WINMM mmioOpenW/mmioDescend/mmioAscend/mmioRead/mmioSeek/mmioClose are
real stdcall handlers that open RIFF/WAVE game files, AVAudioEngine is restarted before a player plays so menu
sound is accepted by the backend, and WS2_32 gethostname/gethostbyname/socket return a clean hostent and real
socket handles; tests cover vs_2_0 and menu shader draws through Metal, mmioOpenW's 3-arg pop and file chunks,
the audio play path, and Winsock socket/hostent; 16.6

fix the fault after the menu draws: WININET imports now run as real stdcall handlers with exact argument
counts (InternetCheckConnectionA takes 3 args, returns FALSE offline with error 12029 and keeps the caller's
stack intact; InternetGetConnectedState / InternetOpenA / InternetOpenUrlA / InternetCloseHandle /
InternetReadFile and other WININET exports have exact counts), the vs_2_0 HLSL vertex shader path compiles the
menu vertex shader with VS_INPUT Position.xy and GbxSampler texcoord math (struct inputs/outputs,
sampler/tex2D, vs_2_0 profile selection) to vs_2_0 bytecode that translates to Metal, and D3D9 Present and
frame loop log lines include elapsed_ms so the next phone log shows the real time to the menu; 16.5

keep the game running after the first D3D9 Present: a frame runner resumes the imported game at the Present
yield, runs to the next Present or a per-frame instruction budget, pumps Win32 timers/messages between frames,
logs frame loop start/stop and a frame line every 60 frames with draws and triangles, keeps the full fault
report, presents the latest Metal scene into the app's MTKView at display refresh, and stops cleanly; tests
cover resume to the next Present, frame counting, Stop, fault reporting and the Swift frame loop; 16.4

fix the data fault after `D3DXGetShaderInputSemantics` on the third ps_2_0 shader.
`D3DXGetShaderInputSemantics` and `D3DXGetShaderOutputSemantics` now treat `pCount` as an out parameter (never
clamp the caller's semantics array by the old count value), so all returned semantics are written into the
caller's buffer (the game reused its sampler count of 3 and read a garbage 4th semantic), and output semantics
decode the full D3D9 register type (oC0 color-output registers); the semantics log prints the shader pointer,
count read/written and returned, and semantics list, and sampler/CTAB names stay intact after HeapAlloc
activity; 16.3

compiled HLSL ps_2_0 bytecode now carries a real CTAB comment, `D3DXGetShaderSamplers` returns the CTAB
sampler names (pointers into the caller's shader copy, matching the `dcl_2d` registers) and the real
`ID3DXConstantTable` methods run in the host (`GetDesc` writes the caller's desc instead of clobbering `this`,
`GetConstantByName`/`GetConstantDesc`/`GetSamplerIndex`/defaults fill real CTAB data, buffers are the CTAB
bytes); 16.2

the game's 5 real HLSL ps_2_0 pixel shaders compile through `D3DXCompileShader` to real ps_2_0 bytecode
(profile-prefixed functions, `#include` ignored, `#ifdef`/`#else`/`#endif`, `float1` and `fpart`/`fpart4`,
const/uniform register defaults, constant arrays with initializer lists, struct locals and returns, casts,
`bool`, `if`/`else`, comparisons, `?:`, compound assignments, constant-bound `for` loops, local arrays,
`tex2Dproj` and `clip`) and each translates to Metal with TMNFShader.c (cmp, texkill, projective texldp,
if_comp/else/endif, source modifiers); 16.1

HLSL ps_2_0 compilation for `D3DXCompileShader` and ps_1_1 assembly gaps. `D3DXCompileShader` now accepts HLSL
pixel shader source for ps_2_0 (object-like `#define` lines, struct input declarations, sampler/texture
declarations, `tex2D` and scalar/vector math with constructors, swizzles, dot, normalize, lerp, saturate,
min/max, abs, frac, rcp, rsqrt, sqrt, pow, clamp) and translates it to real ps_2_0 bytecode; ps_1_1 assembly
accepts a leading `+` on an instruction line, attached source modifiers such as `t0_bx2`, the `1-r0`
complement form and write masks on destination swizzles. `D3DXCompileShader` and `D3DXAssembleShader` log the
full source text with the result, byte-code size and shader version, and the exported startup log keeps all of
its lines (the early-line truncation line is gone; the log buffer holds 1 MB). 16.0: real `D3DXCompileShader`,
shader helpers, vertex declarators, matrix/vector math and D3DX buffer/texture/mesh/effect-pool creation.
`D3DXCompileShader` assembles the game's shader source (vs_1_1 / ps_1_1 style, prepending the profile when the
source has no version line) into D3D9 bytecode, returns a real ID3DXBuffer (and an ID3DXConstantTable when
asked), writes an error buffer and returns D3DERR_INVALIDCALL with a null shader on bad source, and logs byte
size and shader version; `D3DXGetShaderSize`, `D3DXGetShaderVersion`, `D3DXFindShaderComment`,
`D3DXDeclaratorFromFVF`, `D3DXFVFFromDeclarator`, `D3DXGetDeclLength`, `D3DXGetDeclVertexSize`,
`D3DXGetFVFVertexSize`, `D3DXCreateBuffer`,
`D3DXMatrixIdentity`/`Multiply`/`MultiplyTranspose`/`Scaling`/`RotationX/Y/Z`/`PerspectiveFovLH`/`OrthoLH`/`Determinant`,
`D3DXVec2/3/4` length/dot/cross/normalize/add/subtract/scale/lerp/minimize/maximize/transform helpers,
`D3DXCreateTexture`, cube/volume texture forwarding, a minimal `ID3DXMesh`
(`D3DXCreateMesh`/`D3DXCreateMeshFVF`) and `D3DXCreateEffectPool` are real; every handler pops its exact
stdcall args and sets its out pointers. 15.9: fix the startup data fault after `D3DXAssembleShader`.
`ID3DXBuffer::GetBufferPointer` (vtable slot 3) takes no arguments and returns the buffer pointer in eax, and
`GetBufferSize` (slot 4) takes no arguments and returns the size in eax. The old handler for slot 3 took an
out pointer and popped one argument, so the game's stack shifted and eax came back 0 as the shader pointer;
its copy loop then read `[esi+3]` from a bad address (offset 0xC954). The 0.15.9 tests check the buffer ABI
and run the copy-loop read from a bad pointer through the fault report. 15.8: the fault report reaches the
exported log, with the missing fault details. The startup log writes now resync the Win32 log length
(`tmnf_win32_log_resync`), so the `[game] stop` / `[game] regs` / `[game] code at eip` lines are no longer
overwritten when the D3D9 and Win32 summaries are appended, and room is made before the report so it always
fits. A data fault reports the faulting instruction's eip; the report adds the module that holds eip with its
offset from the image base, the 8 dwords at esp, and the last 4 Win32 or D3D9 calls with their ret addresses.
15.7: dot shader versions and M4x4 translation. `D3DXAssembleShader` now accepts both separators in shader
versions (`vs.1.1` / `vs_1_1`, `ps.1.4` / `ps_1_4`, any case, versions 1.1 to 3.0), and
`tmnf_translate_dx9_shader` translates `m4x4` (op 20: `dst = src` times the 4x4 matrix in `c#..c#+3`, row
vector on the left) alongside the vs_1_1 outputs (`oPos`, `oT0`/`oT1`) and constants, so the game's own
`vs.1.1` shader assembles and translates. 15.6: `D3DXAssembleShader` assembles shader text into D3D9 bytecode
(DCL, DEF/DEFI/DEFB, SM2 arithmetic/matrix/texture instructions), returns S_OK with an ID3DXBuffer and fills
the error buffer on bad source; `SetMaterial` (slot 49) and `GetMaterial` (slot 50) are real calls. 15.5:
`D3DXGetDriverLevel` and exact d3dx9 arg counts. 15.4: `D3DXCheckVersion`, the shader profiles, the D3D9
synthetic draw fix and the d3dx9 import log line. 15.3: the FPS cap above 60 works
(`CADisableMinimumFrameDurationOnPhone` true; `CADisplayLink` with `preferredFrameRateRange`: 30, 60 and 120
exact, Uncapped the display max; the FPS sheet shows the active cap and the display max; 90 FPS was removed in
PR #9). 15.2: Steam sign-in no longer gets stuck on "checking Steam Guard code". 15.1: the FPS cap applies.
15.0: RPCRT4 `UuidToStringA` and friends; the stdcall `@N` arg-count fix and binkw32 handlers. Earlier: WINMM
timing, `DDRAW` fallback, path mapping, window creation and the message loop; file calls resolve under the
app-private Game folder with case-insensitive lookups; Win32 threads, the JIT hook, OpenAL, DirectInput8, the
non-blocking message loop and the D3D9/Metal draw path are in the app; architecture in `ARCHITECTURE.md` (see
issue #1).
