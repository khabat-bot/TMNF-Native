# Input layer: on-screen controls, keyboard and cursor mode

This folder is a self-contained input and UI layer for TMNF-Native. It has no
web view and no third-party code. It does not touch the interpreter, the Win32
call layer, the DirectInput layer, the Metal renderer or the game loop. It only
reports what the user does through `GameInputRouter`, and the game layer
decides how to use it.

All files are under `App/Input/` and are picked up by the existing
`project.yml` (`sources: - App`) with no project change.

## Files

| File | What it does |
| --- | --- |
| `GameInput.swift` | `TmnfKey`, `TmnfMouseButton`, `TmnfKeyCatalog`, `GameInputDelegate` and `GameInputRouter`. The catalog holds names, labels, Windows virtual-key codes and IBM PC set 1 scan codes (with the E0 flag) for every selectable key. `TmnfKeyCatalog.parse("F2")` turns short user text into a key. |
| `TouchControlLayout.swift` | `TouchButtonSpec` (label, key name, position, size, opacity, tap-only), the default layout and `TouchControlStore`, which saves the layout in app-private `UserDefaults`. |
| `ControlPadView.swift` | The on-screen buttons. Tracks every finger by its `UITouch` identity, so several keys are held at once. A finger that slides from one button to another releases the old key and presses the new one without lifting. Edit mode: drag a button to move it. |
| `CursorTouchView.swift` | Cursor mode. Drag = move the pointer (relative movement). Tap = left click at the current pointer position. There is no separate Click button. |
| `OnScreenKeyboardPanel.swift` | Text entry bar for the game's text boxes. Sends typed text and special keys. It closes with the red **Close** button, the green **Done** key, a tap outside the bar, or Return. |
| `InputOverlayView.swift` | `InputOverlayModel` (state), `InputOverlayView` (overlay with the top bar, edit bar with size/opacity sliders, add-key picker, reset) and `KeyPickerView`. |

## What the user can do

* **Buttons**: keys such as F2, Delete, Esc, Enter and the arrow keys. Each
  button has its own position, size and opacity. The edit bar moves, resizes
  (size slider, 36...220 pt), fades (opacity slider, 0.15...1) and deletes a
  button, adds a key from the catalog, and resets the layout. The layout is
  kept between launches.
* **Multiple fingers**: each finger holds its own key. Two fingers on the same
  key are counted, and the key goes up only when the last finger lifts.
* **Hold through sliding**: a finger that slides to another button switches
  the held key without lifting. If it slides over a gap, the last key stays
  down until the finger lands on a button or lifts.
* **Keyboard**: a text field with the iPhone keyboard plus Paste, Tab, Enter,
  Backspace, Done and Close.
* **Cursor mode**: drag to move the pointer, tap to click.

## How the game layer hooks in

The game layer implements `GameInputDelegate` (or sets the closures on
`GameInputRouter`) and adds the overlay over the game view. No file outside
`App/Input/` is changed by this folder.

```swift
@StateObject private var inputModel = InputOverlayModel()
private let inputRouter = GameInputRouter()

// In the game screen body:
ZStack {
    GameView(...)                       // your Metal / game view
    InputOverlayView(model: inputModel, router: inputRouter)
}
// Give the overlay the same frame as the game view.
```

```swift
final class GameInputBridge: GameInputDelegate {
    func inputKeyDown(_ key: TmnfKey) {
        // key.virtualKey  -> VK_* for Win32 (WM_KEYDOWN, GetAsyncKeyState, ...)
        // key.scanCode   -> DirectInput scan code
        // key.extended   -> true for E0-prefixed keys (arrows, Delete, ...)
    }
    func inputKeyUp(_ key: TmnfKey) { /* release the key */ }
    func inputText(_ text: String) {
        // One WM_CHAR per character.
    }
    func inputPointerMove(to position: CGPoint) {
        // Pointer position, normalized 0...1 in the game view, origin top-left.
        // Map it to the game client area: x = position.x * clientWidth, y = position.y * clientHeight.
    }
    func inputMouseButton(_ button: TmnfMouseButton, isDown: Bool) {
        // Left/right/middle button down or up at the current pointer position.
    }
    func inputReleaseAll() {
        // Optional: clear all key and button state.
    }
}

inputRouter.delegate = bridge     // or: inputRouter.onKeyDown = { key in ... }
```

Notes for the bridge:

* Every delegate call happens on the main thread.
* `inputKeyDown` / `inputKeyUp` are balanced. Press and hold is one down and
  one up; a tap is a down and an up about 0.09 s later (set
  `inputRouter.tapHoldTime` to change this). A game loop that polls key state
  sees the key down for at least one frame.
* `GameInputRouter` keeps `heldKeys`, `pointerPosition` and `isDown(_:)` for
  polling. Copy what you need into the game layer's own state.
* The input layer reports only key and mouse *state and position*. It does not
  call `tmnf_core_*`, `tmnf_win32_*`, `tmnf_dinput8_*` or the Metal renderer.
  Connecting these events to the existing stubs (for example `GetAsyncKeyState`,
  `GetKeyState`, `GetKeyboardState`, `win_cursor_pos`, `SetCursorPos` and the
  DirectInput `GetDeviceState` slots) is the job of the game layer.
* Call `inputRouter.releaseAll()` when the game view disappears or the app goes
  to the background, so no key stays held.

## Storage and privacy

* The button layout is stored in `UserDefaults` inside the app container
  (app-private storage). No files are written to the Files app and no folder is
  exposed.
* No web view and no network code.
* This folder adds no game files, no installers and no Steam content. The
  emulator credit for rstreefland (tmnf-wasm) stays in the top-level README.

## What is not in this folder

* No change to the app version (0.6.0 is owned by the game layer work).
* No change to `ContentView.swift`, `StartupBridge.swift`, `TMNFWin32.*`,
  `TMNFDInput8.*`, `TMNFCore.*`, `x86_*` or the renderer.
* No fake link to the interpreter or the renderer: to see the overlay in the
  app, add the `ZStack`/overlay shown above in the game screen, and implement
  the delegate in the game layer.
