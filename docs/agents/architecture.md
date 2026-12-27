# Architecture: running TmForever.exe natively on iOS

This document answers one question: **what is the best route to a native iOS app that runs `TmForever.exe`?**

It is written for the next steps, not for the Step 1 skeleton. It assumes the rules in issue #1 and its correction comment:

- iOS 16.4 or newer, iPhone, sideloaded with a free Apple ID.
- No web view.
- Game files come from the user's own installer or `TmForever.exe` and stay in app-private storage. No game files or Steam content are committed, and there is no Files-app/VFS exposure.
- rstreefland did the hard work on `tmnf-wasm`; the native app must credit him.
- StikDebug is available, but only when the app is launched through it. A debugger-attached process can grant its own W^X JIT allocator; this is how the eventual x86-to-arm64 JIT can run. JavaScriptCore does not get JIT this way.

The code in `vendor/tmnf-wasm/` is the reference implementation. The old `TMNF-iOS` app is a read-only reference for the Swift pieces and the unsigned-IPA workflow that are still useful.

## What the browser port does today

`tmnf-wasm` is a complete browser runtime:

- `src/wasm/x86_core.c`, `x86_hle.h`, `x86_fpu.h`, `x86_sse.h`, `x86_mem.h` and `x86_jit_rt.h` are the C x86-32 interpreter, x87/SSE state, and fast HLE hooks (about 5.5k lines of C).
- `src/runtime/x86_jit.js` (about 3.2k lines) decodes hot x86 functions and emits WebAssembly modules at runtime.
- The rest of `src/runtime/*.js` and `public/main.js` (about 24k lines of JavaScript) provides the PE loader, Win32 HLE, D3D9/WebGL2 renderer, shader translator, DirectInput, OpenAL, networking, OPFS/VFS, installer extraction and browser UI.

The browser API surface is not small. A static search of the JavaScript sources for the browser APIs it uses gives these matching-line counts (overlaps exist; these are line hits, not unique call counts):

| Area | Matches | Main files |
| --- | ---: | --- |
| `document.*` | 78 | `public/main.js` (76), `input_bridge.js` (2) |
| `window.*` | 30 | `public/main.js` (24), `input_bridge.js` (4), `net_bridge.js` (2) |
| `navigator.*` | 20 | `public/main.js` (10), `opfs_store.js` (8), `sw.js` (1), `import_worker.js` (1) |
| events, fullscreen, storage flags | 95 | `public/main.js` (78), `sw.js` (4), `input_bridge.js` (13) |
| fetch/XHR/WebSocket/worker/OPFS/blob | 57 | `public/main.js` (8), `sw.js` (4), `browser_vfs.js` (5), `import_worker.js` (13), `net_win32.js` (1), `net_bridge.js` (9), `opfs_store.js` (17) |
| audio/timing | 55 | `openal.js` (13), `public/main.js` (10), `x86_jit.js` (7), `webgl2_renderer.js` (4), `win32.js` (4), `engine.js` (4) and six smaller files |
| WebGL2/WebAssembly | 24 | `webgl2_renderer.js` (10), `x86_jit.js` (7), `engine.js` (4), `win32.js` (1), `d3d9.js` (1), `inno_extractor.js` (1) |

That covers at least these distinct browser surfaces: DOM selection and creation, events, fullscreen, screen and device-pixel queries, `matchMedia`, `URLSearchParams`, `localStorage`, service workers, `WebGL2RenderingContext` and extensions, `AudioContext`/gain/buffer APIs, `requestAnimationFrame`, timers, `fetch`, `XMLHttpRequest`, `WebSocket`, Web Workers, `postMessage`, OPFS `FileSystemDirectoryHandle`, `File.slice`, `createWritable`, `createSyncAccessHandle`, `URL.createObjectURL`, and `WebAssembly.Memory`, `Module`, `Instance` and `instantiate`.

This is why "run the same JS in JavaScriptCore" is not a small port.

## Route A: keep the JavaScript runtime in JavaScriptCore

What it would take:

- Embed the `tmnf-wasm` JavaScript runtime in the app and run it in JavaScriptCore.
- Replace its browser APIs with native bindings: WebGL2 to Metal, OPFS and file access to app-private storage, AudioContext to AVAudioEngine, input events to UIKit touch/keyboard, fetch/WebSocket to URLSession or sockets, timers and rAF to a display link, and the worker/service-worker distinction to native threads or a single-threaded queue.
- Still write and maintain the x86-to-WebAssembly translator, and load WebAssembly modules from JavaScriptCore.

What can be reused:

- The whole browser runtime (about 24k lines of JavaScript) and the existing shader/Windows logic without rewriting them in C.
- Much of `public/main.js`'s UI could be rebuilt in SwiftUI, but the runtime-facing browser API replacement is still required.

Biggest risks:

- **JavaScriptCore cannot JIT in a sideloaded app.** Its JIT needs Apple's private `dynamic-codesigning` entitlement (or `com.apple.security.cs.allow-jit`), which the free-ID app does not have. The debugger-attach JIT that StikDebug/SideStore provides only helps code that brings its own W^X allocator. JavaScriptCore falls back to its interpreter, and the x86-to-JS game is far too slow in that interpreter. This is the correction that rules Route A out for now.
- Replacing the WebGL2 API surface with Metal is large, and the browser runtime's thread/worker/service-worker assumptions do not map cleanly to an app.

Rough size: keep about 24k lines of JavaScript, plus roughly 12–18k new lines of Swift/Objective-C++/Metal for the native bindings, host and WebGL2-to-Metal path. Most of the existing JavaScript runtime still has to execute.

**Verdict: not viable for the first native app unless a later JavaScriptCore gains a usable JIT.** It is worth revisiting if JSC ever gets a JIT entitlement for sideloaded apps, because it would reuse the most code.

## Route B: own x86-to-arm64 JIT in C

What would take:

- Replace JavaScriptCore entirely with a small native C/Swift runtime.
- Port the C x86 core to native arm64. The interpreter, CPU state, x87/SSE helpers and HLE tables are already C; remove the WASM import/export glue and give the memory helpers a guest-memory base window.
- Write an x86-to-arm64 JIT in C: decode, basic-block cache, flag handling, calls/returns, x87 and SSE/SSE2, self-modifying-code handling, and a code cache.
- Request debugger-attached W^X executable pages through the StikDebug protocol; on iOS 26 this needs the app-side breakpoint/executable-region support.
- Port the PE loader and Win32 HLE to C/Swift.
- Translate D3D9 to Metal, using `d3d9.js`, `dx9_shader.js` and `webgl2_renderer.js` as the semantic reference. Port `dxt.js` texture decoding.
- Port OpenAL to AVAudioEngine, DirectInput to UIKit/keyboard, the VFS to app-private storage, and the relay/network code to sockets or URLSession.
- Build the SwiftUI shell and touch controls.

What can be reused:

- The C x86 interpreter and HLE fast paths from `src/wasm/` (the main borrowed logic).
- `x86_jit.js` is a working specification for decoding, control flow, x87/SSE lowering and hot-function queues, but its output is WebAssembly, so its code generator is not directly reusable.
- `win32.js`, `hle_fast.js`, `d3d9.js`, `dx9_shader.js`, `dxt.js`, `webgl2_renderer.js`, `dinput8.js`, `openal.js`, `vfs.js`, `opfs_store.js`, `net_bridge.js` and `net_win32.js` are complete behaviour references for their native replacements.
- `inno_extractor.js` and `lzma_dec.c` describe installer unpacking; the LZMA C decoder can be reused.
- `project.yml` and the workflow from `TMNF-iOS` show the XcodeGen and unsigned-IPA setup.

Biggest risks:

- **JIT W^X on iPhone.** The JIT only works when the app is launched through StikDebug; on iOS 26 it needs app-side protocol support. An app not launched this way must still fall back to the interpreter.
- **JIT correctness.** Self-modifying code, x87/SSE semantics, call/return, exceptions and flags are hard. The existing `tmnf-wasm` JIT is the test oracle and a source of test cases.
- **D3D9-to-Metal.** Shader translation and render-state emulation are the largest single subsystem after x86. WebGL2 hides some of this today.
- **Memory layout.** The C core casts 32-bit guest addresses to host pointers. A 64-bit iOS process needs a guest-memory base added to every access or a reserved low mapping; a 1 GB guest window must not collide with the app's 64-bit address space and must stay within iPhone memory limits.
- **Performance.** The target is 60 fps. The bridge, draw call batching, shader cache, texture uploads and JIT code cache all matter.

Rough size: reuse about 5.5k lines of C as a base, use about 3.2k lines of JIT JS and 24k lines of Windows JS as behaviour specifications, and write roughly 15–22k new/adapted lines of C/Swift/Metal (arm64 JIT 4–6k, JIT memory/StikDebug support 1–2k, PE/memory 1–2k, Win32 HLE 4–6k, D3D9/shader/Metal 5–8k, input/audio/VFS/network 2–3k, plus the SwiftUI shell).

## Route B-fed: interpreter first, then the same JIT

This is not a different final architecture: it ends at Route B. The difference is the delivery order.

First build a native C x86 interpreter path, reusing the C core, and run the exe through it with the PE loader, Win32 HLE, a first D3D9-to-Metal renderer, audio, input and app-private VFS. No executable JIT pages are needed for this step, so the app works when it is not launched through StikDebug. Then swap the hot-function hook to the arm64 JIT once the interpreter runs the exe.

What can be reused:

- The same C core and behaviour references as Route B.
- The interpreter is already the reference path in `x86_core.c`; the JIT can be added behind the existing hot-function/entry hook instead of replacing the interpreter.

Biggest risks:

- The same D3D9-to-Metal, memory and 60 fps risks remain, just later.
- The interpreter will be too slow for comfortable play. It is a correctness and bring-up path, not the final performance target.
- The JIT must fit the interpreter's hook points and handle the same guest state; designing that interface before the first JIT is important.

Rough size: the same final size as Route B (about 15–22k new/adapted lines in total). The first interpreter slice is roughly 10–15k lines (C core port, PE/memory, enough Win32 HLE, D3D9-to-Metal, audio/input/VFS and SwiftUI); the arm64 JIT adds roughly 5–8k lines afterwards. These are order-of-magnitude estimates, not a schedule.

## Recommendation: Route B-fed, interpreter first

Use **Route B-fed**: own x86-to-arm64 JIT in C, but ship the native interpreter path first and add the JIT behind the same hot-function hook afterwards.

Reasons:

1. It boots and proves the real exe, PE loader, Win32 HLE, Metal renderer, audio, input and VFS without needing StikDebug or executable pages. That makes the first iPhone test possible and gives a fallback when the debugger is not attached.
2. It isolates the highest-risk iOS-only piece — debugger-attached W^X JIT and the iOS 26 app-side protocol — until there is a working game to test it against.
3. The interpreter path and the JIT share the C core, CPU state and hooks. The JIT is still required for playable speed; the interpreter is not the final answer.

## Swift and workflow reuse from the old `TMNF-iOS` app

The old app is a Swift + WKWebView wrapper. Its game view and asset serving are not reusable, but these parts are:

- `App/TouchControlsView.swift` (1,207 lines): editable, multi-touch control buttons with layouts stored in `UserDefaults`. Reuse the layout/editing model and key mapping; send VK codes to the native input queue instead of `KeyboardEvent`s.
- `App/KeyBridge.swift` (271 lines): key code catalog and typed-text mappings. Reuse the catalog in the native input bridge; drop the JavaScript injection.
- `App/RelayServer.swift` (63 lines), `Relay/tmnf_relay_ios.c` (134 lines) and `Relay/relay_host_test.c` (35 lines): in-app relay and its host test can be kept, subject to the native runtime's network interface.
- `App/SteamPresence.swift` (400 lines) and `App/SwiftSteam/`: Steam sign-in and `CMsgClientGamesPlayed` for app 11020 can be reused for Steam playing status (priority 2).
- `App/SteamPanelView.swift` (428 lines), `TypePanelView.swift` (465 lines) and `LogPanelView.swift` (147 lines): UI/behaviour references for panels. Rewire them to the native runtime, not WKWebView.
- `App/FilesPanelView.swift` (413 lines): useful as an in-app file picker/import UI reference. Keep storage in the app container and do not enable iOS Files-app/VFS exposure.
- `App/GameViewController.swift` (1,550 lines), `LocalServer.swift` (418 lines), `AddonScripts/` and `patches/`: mostly WKWebView and browser-port glue, not part of the native game runtime. Reuse version-label logic if useful.
- `project.yml` and `.github/workflows/build.yml` from `TMNF-iOS`: direct models for the XcodeGen skeleton and the macOS unsigned-IPA workflow. Keep the new app's own bundle id and target name.

## Suggested next slices after this skeleton

1. Port the C x86 core and PE loader to a native command-line harness; run the exe's startup and log PE/imports.
2. Add enough Win32 HLE and D3D9-to-Metal to render the menus with the interpreter.
3. Add input, audio and app-private game storage; get an iPhone boot with the interpreter.
4. Add the arm64 JIT behind the hot-function hook and launch through StikDebug.
5. Wire the old Swift touch controls, in-app relay and Steam presence (multiplayer first, then Steam status, then car skin/mod import).
