import SwiftUI

/// State for the input overlay: button layout, edit mode, cursor mode and the
/// on-screen keyboard. The layout is saved in app-private storage.
@MainActor
final class InputOverlayModel: ObservableObject {
    @Published var specs: [TouchButtonSpec]
    @Published var editing = false
    @Published var selectedID: String?
    @Published var buttonsVisible = true
    @Published var cursorMode = false
    @Published var keyboardOpen = false
    @Published var keyboardText = ""
    /// In the layout editor, collapses the header and edit bar so a control
    /// sitting under them can be picked and dragged.
    @Published var editorChromeCollapsed = false
    /// 0.16.25: hides the control toolbar toggles, the on-screen keys and the
    /// pointer dot with one tap. The hide/show control itself stays visible so
    /// one tap restores them; hidden layers leave the view tree.
    @Published var controlsHidden = false

    private let persist: ([TouchButtonSpec]) -> Void
    private let persistKeyboardPanel: (KeyboardPanelPosition) -> Void
    /// The layout as it was when the editor opened; Cancel restores it.
    private var originalSpecs: [TouchButtonSpec]?
    /// 0.16.27: where the on-screen keyboard panel sits between the bars.
    @Published var keyboardPanelCenter: KeyboardPanelPosition

    init(
        specs: [TouchButtonSpec] = TouchControlStore.load(),
        persist: @escaping ([TouchButtonSpec]) -> Void = TouchControlStore.save,
        keyboardPanelCenter: KeyboardPanelPosition = KeyboardPanelStore.load(),
        persistKeyboardPanel: @escaping (KeyboardPanelPosition) -> Void = { KeyboardPanelStore.save($0) }
    ) {
        self.specs = specs
        self.persist = persist
        self.persistKeyboardPanel = persistKeyboardPanel
        self.keyboardPanelCenter = keyboardPanelCenter.clamped()
    }

    /// Moves the on-screen keyboard panel (clamped so it stays reachable) and
    /// saves its position for the next time the keyboard opens.
    func moveKeyboardPanel(to center: KeyboardPanelPosition) {
        let clamped = center.clamped()
        keyboardPanelCenter = clamped
        persistKeyboardPanel(clamped)
    }

    func save() {
        persist(specs)
    }

    /// Saves immediately only outside the layout editor; inside the editor
    /// the changes are applied on Save and thrown away on Cancel.
    private func persistIfNotEditing() {
        if !editing { save() }
    }

    // MARK: Selection and editing

    func selectedSpecIndex() -> Int? {
        guard let id = selectedID else { return nil }
        return specs.firstIndex(where: { $0.id == id })
    }

    /// Opens (true) or saves (false) the layout editor. Entering the editor
    /// keeps a copy of the current layout so Cancel can restore it.
    func setEditing(_ on: Bool) {
        if on {
            guard !editing else { return }
            originalSpecs = specs
            editing = true
            keyboardOpen = false
            editorChromeCollapsed = false
        } else {
            commitEditing()
        }
    }

    /// Applies the edited layout: the controls on the game screen stay where
    /// they were, only their saved values change.
    func commitEditing() {
        originalSpecs = nil
        editing = false
        selectedID = nil
        save()
    }

    /// Discards every change made in the layout editor.
    func cancelEditing() {
        if let originalSpecs {
            specs = originalSpecs
        }
        originalSpecs = nil
        editing = false
        selectedID = nil
    }

    /// Closes the on-screen keyboard (Close button, Done, Return or a tap
    /// outside the text bar).
    func closeKeyboard() {
        keyboardOpen = false
    }

    /// Shows or hides the whole control overlay (toolbar toggles, on-screen
    /// keys and pointer dot) with one tap. Hiding closes the keyboard and
    /// leaves the hide/show control on screen to restore everything.
    func toggleControls() {
        controlsHidden.toggle()
        if controlsHidden {
            keyboardOpen = false
        }
    }

    /// True when the on-screen keys belong in the view tree. Hidden controls
    /// are removed so they take no touches and taps reach the game.
    var showsControlPad: Bool {
        !controlsHidden && buttonsVisible && !keyboardOpen && !editing
    }

    /// True when the cursor touchpad layer and its pointer dot should show.
    var showsCursorLayer: Bool {
        !controlsHidden && cursorMode && !editing && !keyboardOpen
    }

    /// True when the on-screen keyboard panel (with its Close and Done
    /// controls) should show. A tap on the game view outside the panel also
    /// closes it.
    var showsKeyboardPanel: Bool {
        keyboardOpen && !controlsHidden && !editing
    }

    /// Opens or closes the on-screen keyboard with one button.
    func toggleKeyboard() {
        if keyboardOpen {
            closeKeyboard()
        } else {
            keyboardOpen = true
        }
    }

    func selectedSizePoints(height: CGFloat) -> Double {
        guard let index = selectedSpecIndex(), height > 0 else {
            return Double(TouchControlLimits.minSide)
        }
        let side = specs[index].size * height
        return Double(max(TouchControlLimits.minSide, min(TouchControlLimits.maxSide, side)))
    }

    func setSelectedSizePoints(_ points: Double, height: CGFloat) {
        guard let index = selectedSpecIndex(), height > 0 else { return }
        let side = max(TouchControlLimits.minSide, min(TouchControlLimits.maxSide, CGFloat(points)))
        specs[index].size = side / height
        persistIfNotEditing()
    }

    func selectedOpacity() -> Double {
        guard let index = selectedSpecIndex() else {
            return Double(TouchControlLimits.maxOpacity)
        }
        let value = max(TouchControlLimits.minOpacity, min(TouchControlLimits.maxOpacity, specs[index].opacity))
        return Double(value)
    }

    func setSelectedOpacity(_ value: Double) {
        guard let index = selectedSpecIndex() else { return }
        specs[index].opacity = max(
            TouchControlLimits.minOpacity,
            min(TouchControlLimits.maxOpacity, CGFloat(value))
        )
        persistIfNotEditing()
    }

    /// Selects a control by its stable id (used by the editor so every
    /// control, including ones under a panel, can be picked).
    func selectSpec(id: String) {
        guard specs.contains(where: { $0.id == id }) else { return }
        selectedID = id
    }

    /// Moves the selected control to a normalized point on the play area.
    func moveSelected(to point: CGPoint) {
        guard let index = selectedSpecIndex() else { return }
        specs[index].cx = max(0, min(1, point.x))
        specs[index].cy = max(0, min(1, point.y))
        persistIfNotEditing()
    }

    /// Change the key and label of the selected button.
    func setSelectedKey(_ key: TmnfKey) {
        guard let index = selectedSpecIndex() else { return }
        specs[index].keyName = key.name
        specs[index].label = key.label
        persistIfNotEditing()
    }

    func addKey(_ key: TmnfKey) {
        let spec = TouchButtonSpec(
            id: "key-" + UUID().uuidString,
            label: key.label,
            keyName: key.name,
            cx: 0.5,
            cy: 0.5,
            size: TouchControlLimits.defaultSizeFraction,
            opacity: 1,
            tapOnly: false
        )
        specs.append(spec)
        selectedID = spec.id
        persistIfNotEditing()
    }

    func deleteSelected() {
        guard let index = selectedSpecIndex() else { return }
        specs.remove(at: index)
        selectedID = nil
        persistIfNotEditing()
    }

    func resetLayout() {
        specs = TouchButtonSpec.defaults()
        selectedID = nil
        persistIfNotEditing()
    }

    /// Called by `ControlPadView` while a button is dragged in edit mode.
    func replaceSpecsFromPad(_ newSpecs: [TouchButtonSpec]) {
        if specs != newSpecs {
            specs = newSpecs
        }
    }
}

/// The complete on-screen input layer. Put it over the game view:
///
/// ```swift
/// ZStack {
///     GameView(...)
///     InputOverlayView(model: inputModel, router: inputRouter)
/// }
/// ```
///
/// It contains:
/// * touch control buttons (adjustable size, position and opacity; several
///   fingers at once; hold through sliding),
/// * the on-screen keyboard with a Close button and a Done key,
/// * cursor mode (tap = click, drag = move pointer).
///
/// The layer only reports through `GameInputRouter`. It does not call the
/// interpreter or the renderer.
struct InputOverlayView: View {
    @ObservedObject var model: InputOverlayModel
    let router: GameInputRouter
    @State private var showKeyPicker = false

    var body: some View {
        GeometryReader { geo in
            ZStack {
                // Cursor mode layer at the back, so the buttons still work on top of it.
                if model.showsCursorLayer {
                    CursorTouchRepresentable(router: router)
                }

                // Touch control buttons.
                if model.showsControlPad {
                    ControlPadRepresentable(model: model, router: router)
                }

                // Tapping outside the keyboard bar closes the keyboard.
                if model.keyboardOpen {
                    Color.black.opacity(0.001)
                        .ignoresSafeArea()
                        .contentShape(Rectangle())
                        .onTapGesture { closeKeyboard() }
                }

                VStack(spacing: 8) {
                    HStack {
                        Spacer()
                        toolbar
                    }
                    if model.editing {
                        editBar(height: geo.size.height)
                    }
                    if model.keyboardOpen {
                        OnScreenKeyboardPanel(
                            text: $model.keyboardText,
                            router: router,
                            onDismiss: { closeKeyboard() }
                        )
                        .frame(maxWidth: 780)
                    }
                    Spacer()
                }
                .padding(.horizontal, 10)
                .padding(.top, 8)
            }
        }
        .sheet(isPresented: $showKeyPicker) {
            KeyPickerView { key in
                model.addKey(key)
            }
        }
    }

    // MARK: Top bar

    private var toolbar: some View {
        HStack(spacing: 6) {
            pill(model.buttonsVisible ? "Hide keys" : "Show keys", active: model.buttonsVisible) {
                model.buttonsVisible.toggle()
            }
            pill(model.editing ? "Done" : "Edit", active: model.editing) {
                model.setEditing(!model.editing)
            }
            pill("Type", active: model.keyboardOpen) {
                if model.keyboardOpen {
                    closeKeyboard()
                } else {
                    model.setEditing(false)
                    model.keyboardOpen = true
                }
            }
            pill("Cursor", active: model.cursorMode) {
                model.cursorMode.toggle()
                if model.cursorMode {
                    model.setEditing(false)
                }
            }
        }
    }

    private func pill(_ title: String, active: Bool, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Text(title)
                .font(.caption.bold())
                .foregroundStyle(.white)
                .padding(.horizontal, 10)
                .padding(.vertical, 6)
                .background(
                    RoundedRectangle(cornerRadius: 8, style: .continuous)
                        .fill(active ? Color.green.opacity(0.55) : Color.black.opacity(0.58))
                )
                .overlay(
                    RoundedRectangle(cornerRadius: 8, style: .continuous)
                        .stroke(Color.white.opacity(0.3), lineWidth: 1)
                )
        }
        .buttonStyle(.plain)
    }

    // MARK: Edit bar

    private func editBar(height: CGFloat) -> some View {
        HStack(spacing: 10) {
            if let index = model.selectedSpecIndex() {
                let spec = model.specs[index]
                Text(spec.label)
                    .font(.caption.bold())
                    .foregroundStyle(.white)
                    .lineLimit(1)
                    .frame(minWidth: 34)
                Text("Size")
                    .font(.caption2)
                    .foregroundStyle(.white.opacity(0.85))
                Slider(
                    value: Binding(
                        get: { model.selectedSizePoints(height: height) },
                        set: { model.setSelectedSizePoints($0, height: height) }
                    ),
                    in: Double(TouchControlLimits.minSide)...Double(TouchControlLimits.maxSide)
                )
                .frame(width: 130)
                Text("Opacity")
                    .font(.caption2)
                    .foregroundStyle(.white.opacity(0.85))
                Slider(
                    value: Binding(
                        get: { model.selectedOpacity() },
                        set: { model.setSelectedOpacity($0) }
                    ),
                    in: Double(TouchControlLimits.minOpacity)...Double(TouchControlLimits.maxOpacity)
                )
                .frame(width: 110)
                barButton("Delete", tint: .red) { model.deleteSelected() }
            } else {
                Text("Tap a button to select it. Drag it to move.")
                    .font(.caption2)
                    .foregroundStyle(.white.opacity(0.85))
            }
            barButton("+ Add key", tint: .green) { showKeyPicker = true }
            barButton("Reset", tint: .gray) { model.resetLayout() }
            barButton("Done", tint: .blue) { model.setEditing(false) }
        }
        .padding(.horizontal, 10)
        .padding(.vertical, 6)
        .background(
            RoundedRectangle(cornerRadius: 12, style: .continuous)
                .fill(Color.black.opacity(0.82))
        )
        .overlay(
            RoundedRectangle(cornerRadius: 12, style: .continuous)
                .stroke(Color.white.opacity(0.25), lineWidth: 1)
        )
    }

    @ViewBuilder
    private func barButton(_ title: String, tint: Color, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Text(title)
                .font(.caption.bold())
                .foregroundStyle(.white)
                .padding(.horizontal, 10)
                .padding(.vertical, 6)
                .background(
                    RoundedRectangle(cornerRadius: 8, style: .continuous)
                        .fill(tint.opacity(0.55))
                )
                .overlay(
                    RoundedRectangle(cornerRadius: 8, style: .continuous)
                        .stroke(Color.white.opacity(0.3), lineWidth: 1)
                )
        }
        .buttonStyle(.plain)
    }

    private func closeKeyboard() {
        model.closeKeyboard()
    }
}

/// Key picker for the edit bar: shows the key catalog and adds the picked key
/// as a new button.
struct KeyPickerView: View {
    let onPick: (TmnfKey) -> Void
    @Environment(\.dismiss) private var dismiss
    @State private var query = ""

    private var keys: [TmnfKey] {
        let q = query.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        guard !q.isEmpty else { return TmnfKeyCatalog.all }
        return TmnfKeyCatalog.all.filter {
            $0.name.lowercased().contains(q) || $0.label.lowercased().contains(q)
        }
    }

    var body: some View {
        NavigationStack {
            VStack(spacing: 10) {
                TextField("Find a key (F8, Del, Numpad5...)", text: $query)
                    .textFieldStyle(.roundedBorder)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled(true)
                    .padding(.horizontal, 16)
                ScrollView {
                    LazyVGrid(columns: [GridItem(.adaptive(minimum: 64), spacing: 8)], spacing: 8) {
                        ForEach(keys, id: \.name) { key in
                            Button {
                                onPick(key)
                                dismiss()
                            } label: {
                                Text(key.label)
                                    .font(.callout.bold())
                                    .foregroundStyle(.white)
                                    .lineLimit(1)
                                    .minimumScaleFactor(0.5)
                                    .frame(maxWidth: .infinity, minHeight: 44)
                                    .background(
                                        RoundedRectangle(cornerRadius: 9, style: .continuous)
                                            .fill(Color.black.opacity(0.7))
                                    )
                                    .overlay(
                                        RoundedRectangle(cornerRadius: 9, style: .continuous)
                                            .stroke(Color.white.opacity(0.25), lineWidth: 1)
                                    )
                            }
                            .buttonStyle(.plain)
                        }
                    }
                    .padding(.horizontal, 16)
                    .padding(.bottom, 16)
                }
            }
            .padding(.top, 10)
            .background(Color(red: 0.08, green: 0.08, blue: 0.12).ignoresSafeArea())
            .navigationTitle("Add key")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("Cancel") { dismiss() }
                }
            }
        }
    }
}



/// Compact play-mode controls for the game screen: cursor mode (laptop-style
/// touchpad), the on-screen keyboard, and one quick control that hides the
/// whole control overlay with a single tap. The hide/show control stays on
/// screen while the controls are hidden so the same tap brings them back.
struct InputControlsBar: View {
    @ObservedObject var model: InputOverlayModel

    var body: some View {
        HStack(spacing: 6) {
            if !model.controlsHidden {
                barButton(
                    title: "Cursor",
                    systemImage: "cursorarrow",
                    active: model.cursorMode,
                    label: model.cursorMode ? "Cursor mode on" : "Cursor mode off"
                ) {
                    model.cursorMode.toggle()
                    if model.cursorMode {
                        model.closeKeyboard()
                    }
                }
                .accessibilityIdentifier("input.cursorToggle")
                barButton(
                    title: "Type",
                    systemImage: "keyboard",
                    active: model.keyboardOpen,
                    label: model.keyboardOpen ? "Close keyboard" : "Open keyboard"
                ) {
                    model.toggleKeyboard()
                }
                .accessibilityIdentifier("input.typeToggle")
            }
            barButton(
                title: model.controlsHidden ? "Show" : "Hide",
                systemImage: model.controlsHidden ? "eye" : "eye.slash",
                active: false,
                label: model.controlsHidden ? "Show controls" : "Hide controls"
            ) {
                model.toggleControls()
            }
            .accessibilityIdentifier("input.hideControls")
        }
        .padding(.horizontal, 6)
        .padding(.vertical, 5)
        .background(
            Capsule(style: .continuous)
                .fill(Color.black.opacity(0.55))
        )
        .overlay(
            Capsule(style: .continuous)
                .stroke(Color.white.opacity(0.25), lineWidth: 1)
        )
    }

    private func barButton(
        title: String,
        systemImage: String,
        active: Bool,
        label: String,
        action: @escaping () -> Void
    ) -> some View {
        Button(action: action) {
            HStack(spacing: 4) {
                Image(systemName: systemImage)
                    .font(.caption.weight(.semibold))
                Text(title)
                    .font(.caption.weight(.semibold))
                    .lineLimit(1)
            }
            .foregroundStyle(.white)
            .padding(.horizontal, 10)
            .frame(minHeight: 40)
            .background(
                RoundedRectangle(cornerRadius: 8, style: .continuous)
                    .fill(active ? Color.green.opacity(0.55) : Color.black.opacity(0.6))
            )
            .overlay(
                RoundedRectangle(cornerRadius: 8, style: .continuous)
                    .stroke(Color.white.opacity(0.3), lineWidth: 1)
            )
        }
        .buttonStyle(.plain)
        .accessibilityLabel(label)
    }
}
