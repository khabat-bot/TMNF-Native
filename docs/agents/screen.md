# Game screen shell

`App/Screen/` holds the screen the user sees and touches: a full-screen Metal
view and a safe-area aware overlay on top. The overlay has the touch controls,
the cursor layer and the on-screen keyboard from `App/Input/`, plus a small top
bar, the edit bar, the log panel and the 440 Hz sound test button.

## Files

- `GameScreenView.swift` — the screen and the overlay layout.
- `GameMetalView.swift` — `MTKView` wrapper and `GameMetalCoordinator`.
- `GameScreenModel.swift` — screen state, `GameScreenBridge`, `GameScreenCommands`.
- `LauncherModel.swift` — decodes the C launcher dialog snapshot and builds the
  native launcher form model (tabs, sections, paired labels and buttons).
- `LauncherWindowLayout.swift` — geometry and hit testing for the rendered
  launcher window (client area, title bar, controls, tabs and child property
  pages, scale-to-fit transform).
- `LauncherWindowRenderer.swift` — draws the active launcher dialog as the
  classic Windows window: title bar, dialog face, bitmap image, buttons,
  check boxes, combo boxes, edits, trackbars, tabs and property pages.
- `LauncherDialogView.swift` — the full-screen launcher window shown while the
  TMNF launcher's Win32 dialog is open; taps, typed text, combo selections and
  trackbar drags go back through `GameScreenModel` to the launcher's Win32
  controls. Editing an edit control shows an input bar with Done; tapping
  outside or Return dismisses the keyboard.
- `GameTopBar.swift` — status line and the top bar buttons. Its Menu also opens
  the Game files, Startup executable, Frame rate and Diagnostics sheets.
- `GameEditBar.swift` — edit bar for the touch buttons.
- `GameScreenFeature.swift` — on/off switch used by the root view.

## What the shell owns

**Layout.** The Metal view fills the screen and ignores the safe area. The
overlay sits inside the safe area in one column: top bar, then the edit bar
(when edit mode is on), then the on-screen keyboard (when open), then the
control layer (cursor layer and control pad). The log panel floats at the top
right of the control layer, below the top bar. Because the edit bar and the
keyboard are below the top bar in the same column, the edit bar never covers
the top bar.

**Top bar.** The status pill shows `v<version> (<build>)`, read from the app
bundle (`CFBundleShortVersionString`, `CFBundleVersion`), and the last startup
summary line from `StartupRunner.runAtLaunch()`. No version is hardcoded. The
buttons are small pills: Edit/Done (edit controls), Keys (show/hide control
pad), Type (on-screen keyboard), Cursor (cursor mode), Log (log panel) and
Sound.

**Sound test.** Sound calls `tmnf_audio_self_test_run()` through
`AudioSelfTestRunner.run()` and prints the result line and the audio log lines
into the log panel. The log panel opens after the test.

**Log panel.** On appear, the shell runs the launch startup check on the game
queue (once) and adds `[launch] Version <version> (<build>)`,
`[startup] running launch check...`, then the whole `StartupResult` log
(`[startup] ...`: import lines, every Win32 call, `[game] stop` with the stop
reason, eip and fault details, the last 20 calls, the missing summary) and the
Metal self-test lines (`[metal] ...`). The full log stays in `logLines` after
the run, so it can be copied at any time. The panel has a **Copy** button
(whole log text to the clipboard) and an **Export** button
(`TMNF-Native-log.txt` through `LogFileExporter` and the share sheet from
`LogSharePresenter`). The Log button in the top bar opens and closes the
panel.

**Input.** `GameInputRouter` is the single input event source.
`ControlPadRepresentable`, `CursorTouchRepresentable` and
`OnScreenKeyboardPanel` report to it in their usual way. The shell does not
change how they report events. `router.releaseAll()` runs when the screen
disappears and when the app leaves the active state.

**`GameScreenModel`** (`@MainActor ObservableObject`):

- `router`, `inputModel` — input router and overlay layout state (editing,
  button visibility, cursor mode, keyboard text).
- `inputDelegate` — replaces the built-in `GameInputBridge`, which turns the
  on-screen keys, text, cursor and mouse into DirectInput state.
- `rendererDelegate` — the `MTKViewDelegate` passthrough; sets
  `GameMetalCoordinator.renderer`. While it is `nil` the Metal view clears to
  a dark colour.
- `session` — `GameSession` (`App/Game/`). It owns the run state and runs
  `StartupRunner.runAtLaunch()` on the game queue
  `com.khabat.tmnf.native.game` (qos userInitiated), never on the main thread.
- `handlers` — optional extra `start` / `stop` closures for the game layer.
- `commands` — `GameScreenCommands { start(), stop(), isRunning }`; they drive
  `session` and are safe from any thread.
- `phase`, `gameState`, `logLines`, `showLog`, `startupLine`, `versionLine`,
  `statusLine`, `isGameActive`.
- `launcher` — the decoded `LauncherSnapshot` while `TmForeverLauncher.exe`'s
  dialog is open; `launcherClick`, `launcherSelect`, `launcherSetText`,
  `launcherSetTrack` forward taps to `GameSession.performLauncherAction`, and
  `launcherImage` returns the cached bitmap for an image control
  (`GameSession.launcherImage` decodes the C bitmap). The launcher window
  covers the game screen until Play hands off to `TmForever.exe` or the
  launcher closes.
- `logText`, `copyLog()`, `exportLog()` — the whole log as text, clipboard
  copy and share sheet for `TMNF-Native-log.txt`.
- UI updates after background work are posted back to the main actor.

**`GameScreenBridge.shared`** is the process-wide access point for the
Win32/CPU layer. `GameScreenBridge.shared.commands` and
`GameScreenBridge.shared.isRunning` are safe to use from any thread.
`GameScreenBridge.shared.model` is the active model; touch its properties from
main-actor code only.

## What the game layer must call

```swift
// Win32/CPU layer, main thread: start and stop the game without blocking the UI.
GameScreenBridge.shared.commands?.start()
GameScreenBridge.shared.commands?.stop()
let running = GameScreenBridge.shared.isRunning

// Game layer, main-actor code (for example a setup object or MainActor.assumeIsolated):
if let model = GameScreenBridge.shared.model {
    model.inputDelegate = myInputSink          // GameInputDelegate
    model.rendererDelegate = myRenderer        // MTKViewDelegate for the real Metal renderer
    model.handlers.start = { /* runs on the game queue */ }
    model.handlers.stop  = { /* runs on the game queue */ }
}
```

## Wiring

- **Game loop.** The Start pill runs the startup entry once through
  `GameSession` (`StartupRunner.runAtLaunch()` on the game queue), then the C
  frame runner keeps the imported game running after its first Present until
  Stop, a fault, or the game exiting. The log panel receives the frame-loop
  start/stop lines, the Present lines and a frame line every 60 frames (draws,
  triangles).
- **Metal present.** `GameMetalCoordinator` presents the latest scene rendered
  by D3D9 Present into its `MTKView` on every display-link tick (aspect fit).
  `rendererDelegate` is the optional hook for a custom `MTKViewDelegate`.
- **Input sink.** `GameInputBridge` (`App/Game/`) feeds key scan codes, typed
  text, normalized pointer positions and mouse buttons to `tmnf_dinput8_*`
  while the session runs, and releases everything on Stop.
- **Root screen.** While the flag is on, the root view shows `GameScreenView`.
  `ContentView` is the import and log screen.

## Switch off

Set `GameScreenFeature.isEnabled = false` in `GameScreenFeature.swift`. The
root view in `TMNFNativeApp.swift` then shows `ContentView` again.
