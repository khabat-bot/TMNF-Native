# UI design rules (TMNF-Native)

Short rules used for the 0.16.1 UI redesign. Written from Apple's Human
Interface Guidelines (layout, typography, color, touch targets, feedback) and
common mobile game-shell practice.

## Touch first

- Every tap target is at least 44 x 44 pt. Space buttons at least 8 pt apart.
- One clear primary action per screen (filled button). Secondary actions are
  outlined; destructive actions are red and never the primary style.
- Keep controls near the bottom of the screen where the thumb can reach.
- The game view stays visible: overlays use compact bars, not full screens.

## Hierarchy and layout

- One screen = one title, one short subtitle, then cards in a single column.
  No side-by-side columns on a phone.
- Use an 8 pt spacing grid (4, 8, 12, 16, 24). Page padding 16 pt.
- Group related items in rounded cards with a 16 pt corner. Avoid more than
  two levels of nesting.
- Long content scrolls; headers and toolbars stay fixed.
- Do not clip text: allow two lines for status/error text and use Dynamic
  Type-friendly fonts (`.subheadline`, `.caption`).

## Look and color

- Dark game look: deep blue-black background gradient, light text,
  translucent white surfaces (7%) with a 14% white stroke.
- One accent color (blue) for active/selected, green for success, orange for
  warnings, red for errors. Never rely on color alone: add an icon or label.
- Monospaced font only for logs, sizes and status numbers.
- Keep contrast high: primary text white, secondary at 72% white, tertiary at
  50% white (never below 50% for readable text).

## Labels and feedback

- Every icon button has a visible label and an accessibility label.
- Load in progress = progress view + text; success/failure = icon + text.
- Errors are short and say what to do next ("Enter account name and
  password", "Check your network and try again").
- Status chips (caps, connection) show current state at a glance.

## Sheets

- Standard `NavigationStack` with an inline title and a "Done" button.
- A sheet starts with its main action/status card; the close button is always
  in the same place (top right).
- Keep form rows 44 pt tall; use checkmarks for selection.

## Consistency

- All screens use `TMNFTheme` (`App/UI/TMNFTheme.swift`) for colors, spacing,
  card style and button styles. Do not hard-code new colors in views.
- Same terminology everywhere: Start/Stop for the game, Connect/Disconnect
  for Steam, Import for game files.

## Game screen

- Play mode shows only what playing needs: the compact top bar (status and
  Start/Stop) and the Menu button. Everything else (Edit controls, Frame rate,
  Game files, Steam, Log, Diagnostics, Sound, top bar switch) lives in the
  Menu, which is closed by default.
- The top bar is a switch. With it off, only the Menu button stays visible.
- Nothing overlays the play area unless the user opens it. The FPS readout is
  an opt-in overlay with a selectable corner (top/bottom left/right).
- Control editing is its own full-screen page: the controls stay in their
  playing positions, Save applies the draft and Cancel restores the original
  layout. Open menus never shift the controls.
- Panels scroll only when their content does not fit; use
  `TMNFAdaptiveScroll`/`TMNFScrollPolicy`.
- The Menu button and the top bar are movable: their normalized positions,
  menu size and opacity are saved with the chrome layout and edited by
  dragging them on the control editor page. Moving them never moves the
  control keys.
- Editor chrome (header, hints, edit bar) is an overlay that never takes
  touches over a control; it can be collapsed so a control underneath can
  always be picked and dragged.

## Control editor

- The editor has one floating panel (no second bar). It holds Exit/Save,
  the selected control's label, key, size, fade and delete, Add/Reset, and
  the Menu button / top bar options. Keep labels beside their sliders and
  all rows aligned.
- The panel can be dragged by its grip: move it by the drag translation so
  it stays under the finger (never jump to the touch point). Its position is
  saved.
- Reset, Exit and Save always ask for confirmation with Confirm/Cancel.
- The button size range goes up to 320 pt so keys can be made very large;
  labels scale down to fit inside the cap.
