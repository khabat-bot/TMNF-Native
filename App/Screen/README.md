# Game screen shell

`App/Screen/` holds the screen the user sees and touches: a full-screen Metal
view and a safe-area aware overlay on top. The overlay has the touch controls,
the cursor layer and the on-screen keyboard from `App/Input/`, plus a small top
bar, the edit bar, the log panel and the 440 Hz sound test button.

The Win32 call layer, the D3D9/Metal renderer, the audio layer and the input
layer are not changed.

## Files

- `GameScreenView.swift` — the screen and the overlay layout.
- `GameMetalView.swift` — `MTKView` wrapper and `GameMetalCoordinator`.
- `GameScreenModel.swift` — screen state, `GameScreenBridge`, `GameScreenCommands`.
- `GameTopBar.swift` — status line and the top bar buttons.
- `GameEditBar.swift` — edit bar for the touch buttons.
- `GameScreenFeature.swift` — on/off switch used by the root view.
- `App/Game/GameSession.swift` — game start glue (background queue, state, log lines).

## What the shell owns

**Layout.** The Metal view fills the screen and ignores the safe area. The
overlay sits inside the safe area in one column: top bar, then the edit bar
(when edit mode is on), then the on-screen keyboard (when open), then the
control layer (cursor layer and control pad). The log panel floats at the top
right of the control layer, below the top bar. Because the edit bar and the
keyboard are below the top bar in the same column, the edit bar never covers
the top bar.

**Top bar.** The status pill shows `v<version> (<build>)`, read from the app
bundle (`CFBundleShortVersionString`, `CFBundleVersion`), the game state
(`idle`, `starting`, `running`, `stopped (reason)`) and the last startup
summary line from `StartupRunner.runAtLaunch()`. No version is hardcoded. The
buttons are small pills: Start or Stop (game run), Edit/Done (edit controls),
Keys (show/hide control pad), Type (on-screen keyboard), Cursor (cursor mode),
Log (log panel) and Sound.

**Game start.** Start calls `GameScreenModel.commands.start()`, which calls
`session.start()`. `GameSession` (`App/Game/`) owns the background queue
`com.khabat.tmnf.native.gamesession` and runs `StartupRunner.runAtLaunch()`:
with the imported `TmForever.exe` in the game folder it calls
`tmnf_startup_run_file`, otherwise `tmnf_startup_run_synthetic`. The summary
line, the detail line and the C log lines go to the log panel. The state goes
`idle` -> `starting` -> `running`; Stop calls `session.stop()` and the state
becomes `stopped (user)`. A failed startup check ends at
`stopped (startup failed)`.

**Sound test.** Sound calls `tmnf_audio_self_test_run()` through
`AudioSelfTestRunner.run()` and prints the result line and the audio log lines
into the log panel. The log panel opens after the test.

**Input.** `GameInputRouter` is the single input event source.
`ControlPadRepresentable`, `CursorTouchRepresentable` and
`OnScreenKeyboardPanel` report to it in their usual way. The shell does not
change how they report events. `router.releaseAll()` runs when the screen
disappears and when the app leaves the active state.

**`GameScreenModel`** (`@MainActor ObservableObject`):

- `router`, `inputModel` — input router and overlay layout state (editing,
  button visibility, cursor mode, keyboard text).
- `inputDelegate` — the `GameInputDelegate` sink; sets `router.delegate`.
- `rendererDelegate` — the `MTKViewDelegate` passthrough; sets
  `GameMetalCoordinator.renderer`. While it is `nil` the Metal view clears to
  a dark colour.
- `handlers` — optional `start` and `stop` closures for the game layer. They
  run on the game queue `com.khabat.tmnf.native.game` (qos userInitiated),
  never on the main thread. The Start/Stop commands use `session` instead.
- `session` — `GameSession` from `App/Game/`. It runs the startup entry on its
  own queue and sends its log lines to the log panel.
- `commands` — `GameScreenCommands { start(), stop(), isRunning }`. `start()`
  and `stop()` call `session.start()` / `session.stop()`.
- `phase`, `gameState`, `isGameActive`, `logLines`, `showLog`, `startupLine`,
  `versionLine`, `statusLine`.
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

## What is not wired yet

- **Full game loop.** The Start button runs the startup entry (the imported
  `TmForever.exe` or the synthetic check) on the `GameSession` queue and shows
  its log lines and state. The game loop, the frame loop and the Win32 core
  are not started. `stop()` only ends the session state; a C startup call that
  is already in flight finishes on its own and its late lines are dropped.
- **Real renderer delegate.** `rendererDelegate` is `nil`, so the screen shows
  a dark clear frame. `TMNFMetalRenderer` is not connected to the `MTKView`.
- **Input sink.** `inputDelegate` is `nil`, so control events stay in the
  router (`router.heldKeys`, `router.pointerPosition`, `router.isDown(...)`)
  and are not sent to Win32 or DirectInput.
- **Old screen.** While the flag is on, `ContentView` (import and log screen,
  startup check and Metal triangle self test) is not shown. It stays in the
  project unchanged.

## Switch off

Set `GameScreenFeature.isEnabled = false` in `GameScreenFeature.swift`. The
root view in `TMNFNativeApp.swift` then shows `ContentView` again.
