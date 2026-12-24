import SwiftUI

/// Full-screen control layout editor.
///
/// There is one floating panel: header actions (Exit, Save), the selected
/// control's properties (label, key, size, fade, delete), the add/reset
/// actions and the Menu/top bar options all live in it. The panel is small
/// and can be dragged by its grip: the move follows the finger by the drag
/// translation, so it never jumps. Its place is saved. Reset, Exit and Save
/// ask for confirmation first. The controls stay in their playing positions
/// on the play area underneath and can always be selected and moved.
struct ControlLayoutEditorView: View {
    @ObservedObject var inputModel: InputOverlayModel
    @ObservedObject var chrome: GameChromeModel
    let router: GameInputRouter
    @Environment(\.dismiss) private var dismiss
    @StateObject private var gate = EditorActionGate()
    @State private var pickerMode: KeyPickerMode?
    @State private var chromeSelection: ChromeSelection?
    @State private var panelDragStart: NormalizedPoint?
    @State private var menuDragStart: NormalizedPoint?
    @State private var topBarDragStart: NormalizedPoint?

    private enum KeyPickerMode: String, Identifiable {
        case add
        case change
        var id: String { rawValue }
    }

    private enum ChromeSelection: Equatable {
        case menu
        case topBar
    }

    var body: some View {
        GeometryReader { geo in
            ZStack {
                Color.black.ignoresSafeArea()

                ControlPadRepresentable(model: inputModel, router: router)

                if chrome.topBarVisible {
                    topBarHandle(size: geo.size)
                }
                menuHandle(size: geo.size)
                editorPanel(size: geo.size)
            }
            .coordinateSpace(name: "editor")
        }
        .preferredColorScheme(.dark)
        .onAppear {
            chrome.beginEditing()
        }
        .sheet(item: $pickerMode) { mode in
            KeyPickerView { key in
                switch mode {
                case .add:
                    inputModel.addKey(key)
                case .change:
                    inputModel.setSelectedKey(key)
                }
            }
        }
        .confirmationDialog(
            gate.pending?.title ?? "",
            isPresented: Binding(
                get: { gate.isPresenting },
                set: { presented in
                    if !presented { gate.cancel() }
                }
            ),
            titleVisibility: .visible
        ) {
            if let action = gate.pending {
                Button(action.confirmTitle, role: action == .reset ? .destructive : nil) {
                    run(action)
                }
                Button("Cancel", role: .cancel) {
                    gate.cancel()
                }
                if !action.message.isEmpty {
                    Text(action.message)
                }
            }
        }
    }

    // MARK: Confirmed actions

    private func run(_ action: EditorAction) {
        switch arm(action) {
        case .reset:
            inputModel.resetLayout()
        case .exit:
            inputModel.cancelEditing()
            chrome.cancelEditing()
            dismiss()
        case .save:
            inputModel.commitEditing()
            chrome.commitEditing()
            dismiss()
        case .none:
            break
        }
    }

    /// Applies the gate: the action only runs after `confirm()` returns it.
    private func arm(_ action: EditorAction) -> EditorAction? {
        if gate.pending != action {
            gate.request(action)
            return nil
        }
        return gate.confirm()
    }

    // MARK: The single editor panel

    private func editorPanel(size: CGSize) -> some View {
        let width = min(size.width - 20, EditorPanelMetrics.maxPanelWidth)
        return VStack(alignment: .leading, spacing: 8) {
            panelHeader(size: size)
            Divider().overlay(TMNFTheme.stroke)
            panelBody(height: size.height)
        }
        .padding(10)
        .frame(width: width)
        .fixedSize(horizontal: false, vertical: true)
        .background(
            RoundedRectangle(cornerRadius: TMNFTheme.cardCorner, style: .continuous)
                .fill(TMNFTheme.surfaceStrong)
        )
        .overlay(
            RoundedRectangle(cornerRadius: TMNFTheme.cardCorner, style: .continuous)
                .stroke(TMNFTheme.stroke, lineWidth: 1)
        )
        .position(
            x: chrome.editorPanelCenter.x * size.width,
            y: chrome.editorPanelCenter.y * size.height
        )
    }

    private func panelHeader(size: CGSize) -> some View {
        HStack(spacing: 6) {
            Image(systemName: "line.3.horizontal")
                .font(.caption.weight(.bold))
                .foregroundStyle(TMNFTheme.textSecondary)
                .frame(width: 28, height: 36)
                .contentShape(Rectangle())
                .gesture(
                    DragGesture(coordinateSpace: .named("editor"))
                        .onChanged { value in
                            // Track the grab point: move by the drag delta so
                            // the panel stays under the finger and never jumps.
                            let start = panelDragStart ?? chrome.editorPanelCenter
                            panelDragStart = start
                            let raw = EditorDrag.center(
                                start: start,
                                translation: value.translation,
                                in: size
                            )
                            chrome.moveEditorPanel(
                                to: EditorDrag.clamped(
                                    raw,
                                    size: EditorPanelMetrics.panelSize,
                                    in: size
                                )
                            )
                        }
                        .onEnded { _ in
                            panelDragStart = nil
                        }
                )
                .accessibilityLabel("Move editor panel")

            Text("Edit controls")
                .font(.subheadline.weight(.semibold))
                .foregroundStyle(TMNFTheme.textPrimary)
                .lineLimit(1)

            Spacer(minLength: 4)

            Button {
                gate.request(.exit)
            } label: {
                Image(systemName: "xmark")
                    .font(.caption.weight(.bold))
                    .foregroundStyle(TMNFTheme.danger)
                    .frame(width: 34, height: 34)
                    .background(
                        RoundedRectangle(cornerRadius: 8, style: .continuous)
                            .fill(TMNFTheme.surface)
                    )
            }
            .buttonStyle(.plain)
            .accessibilityLabel("Exit editor")

            Button {
                gate.request(.save)
            } label: {
                Image(systemName: "checkmark")
                    .font(.caption.weight(.bold))
                    .foregroundStyle(.white)
                    .frame(width: 34, height: 34)
                    .background(
                        RoundedRectangle(cornerRadius: 8, style: .continuous)
                            .fill(TMNFTheme.accent)
                    )
            }
            .buttonStyle(.plain)
            .accessibilityLabel("Save layout")
        }
    }

    @ViewBuilder
    private func panelBody(height: CGFloat) -> some View {
        switch chromeSelection {
        case .menu:
            chromeTitle("Menu button") { chromeSelection = nil }
            sliderRow(
                title: "Size",
                value: Binding(
                    get: { Double(chrome.menuLayout.size) },
                    set: { chrome.setMenuSize(CGFloat($0)) }
                ),
                range: Double(GameMenuLayout.minSize)...Double(GameMenuLayout.maxSize),
                valueText: "\(Int((chrome.menuLayout.size * 100).rounded()))%"
            )
            sliderRow(
                title: "Fade",
                value: Binding(
                    get: { Double(chrome.menuLayout.opacity) },
                    set: { chrome.setMenuOpacity(CGFloat($0)) }
                ),
                range: Double(GameMenuLayout.minOpacity)...Double(GameMenuLayout.maxOpacity),
                valueText: "\(Int((chrome.menuLayout.opacity * 100).rounded()))%"
            )
        case .topBar:
            chromeTitle("Top bar") { chromeSelection = nil }
            HStack(spacing: 8) {
                Button("Move to top") {
                    chrome.moveTopBar(to: NormalizedPoint(x: 0.5, y: 0.085))
                }
                .buttonStyle(.tmnfSecondary)
                Button("Move to bottom") {
                    chrome.moveTopBar(to: NormalizedPoint(x: 0.5, y: 0.915))
                }
                .buttonStyle(.tmnfSecondary)
            }
        case .none:
            if let index = inputModel.selectedSpecIndex() {
                let spec = inputModel.specs[index]
                HStack(spacing: 6) {
                    Text(spec.label)
                        .font(.caption.weight(.semibold))
                        .foregroundStyle(TMNFTheme.textPrimary)
                        .lineLimit(1)
                        .padding(.horizontal, 8)
                        .frame(minHeight: 32)
                        .background(
                            RoundedRectangle(cornerRadius: 8, style: .continuous)
                                .fill(TMNFTheme.surface)
                        )
                    Spacer(minLength: 2)
                    iconButton("keyboard", label: "Change key") { pickerMode = .change }
                    iconButton("trash", label: "Delete control") { inputModel.deleteSelected() }
                }

                sliderRow(
                    title: "Size",
                    value: Binding(
                        get: { Double(inputModel.selectedSizePoints(height: height)) },
                        set: { inputModel.setSelectedSizePoints($0, height: height) }
                    ),
                    range: Double(TouchControlLimits.minSide)...Double(TouchControlLimits.maxSide),
                    valueText: "\(Int(inputModel.selectedSizePoints(height: height).rounded())) pt"
                )

                sliderRow(
                    title: "Fade",
                    value: Binding(
                        get: { Double(inputModel.selectedOpacity()) },
                        set: { inputModel.setSelectedOpacity($0) }
                    ),
                    range: Double(TouchControlLimits.minOpacity)...Double(TouchControlLimits.maxOpacity),
                    valueText: "\(Int((inputModel.selectedOpacity() * 100).rounded()))%"
                )
            } else {
                Text("Tap a control to select it. Drag it to move it.")
                    .font(.caption)
                    .foregroundStyle(TMNFTheme.textSecondary)
            }

            HStack(spacing: 6) {
                Button {
                    pickerMode = .add
                } label: {
                    Label("Add control", systemImage: "plus")
                        .font(.caption.weight(.semibold))
                }
                .buttonStyle(.tmnfSecondary)

                Spacer(minLength: 2)

                Button {
                    gate.request(.reset)
                } label: {
                    Label("Reset", systemImage: "arrow.counterclockwise")
                        .font(.caption.weight(.semibold))
                }
                .buttonStyle(.tmnfDestructive)
            }
        }
    }

    private func chromeTitle(_ title: String, done: @escaping () -> Void) -> some View {
        HStack {
            Text(title)
                .font(.caption.weight(.semibold))
                .foregroundStyle(TMNFTheme.textPrimary)
            Spacer()
            Button("Done", action: done)
                .font(.caption.weight(.semibold))
                .foregroundStyle(TMNFTheme.accent)
                .buttonStyle(.plain)
        }
    }

    private func sliderRow(
        title: String,
        value: Binding<Double>,
        range: ClosedRange<Double>,
        valueText: String
    ) -> some View {
        HStack(spacing: 8) {
            Text(title)
                .font(.caption2)
                .foregroundStyle(TMNFTheme.textSecondary)
                .frame(width: 32, alignment: .leading)
            Slider(value: value, in: range)
                .tint(TMNFTheme.accent)
                .frame(height: 24)
            Text(valueText)
                .font(.caption2.monospacedDigit())
                .foregroundStyle(TMNFTheme.textSecondary)
                .frame(width: 44, alignment: .trailing)
        }
    }

    private func iconButton(_ systemImage: String, label: String, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Image(systemName: systemImage)
                .font(.caption.weight(.semibold))
                .foregroundStyle(TMNFTheme.textPrimary)
                .frame(width: 34, height: 34)
                .background(
                    RoundedRectangle(cornerRadius: 8, style: .continuous)
                        .fill(TMNFTheme.surface)
                )
                .overlay(
                    RoundedRectangle(cornerRadius: 8, style: .continuous)
                        .stroke(TMNFTheme.stroke, lineWidth: 1)
                )
        }
        .buttonStyle(.plain)
        .accessibilityLabel(label)
    }

    // MARK: Movable play chrome handles

    private func menuHandle(size: CGSize) -> some View {
        let minSide = min(size.width, size.height)
        let side = minSide * chrome.menuLayout.size
        return Text("Menu")
            .font(.caption.weight(.semibold))
            .foregroundStyle(.white)
            .frame(width: side, height: side)
            .background(
                RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                    .fill(TMNFTheme.surfaceStrong)
            )
            .overlay(
                RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                    .stroke(chromeSelection == .menu ? TMNFTheme.accent : TMNFTheme.strokeStrong,
                            lineWidth: chromeSelection == .menu ? 2 : 1)
            )
            .opacity(chrome.menuLayout.opacity)
            .position(
                x: chrome.menuLayout.center.x * size.width,
                y: chrome.menuLayout.center.y * size.height
            )
            .gesture(
                DragGesture(coordinateSpace: .named("editor"))
                    .onChanged { value in
                        let start = menuDragStart ?? chrome.menuLayout.center
                        menuDragStart = start
                        chromeSelection = .menu
                        inputModel.selectedID = nil
                        chrome.moveMenu(
                            to: EditorDrag.center(
                                start: start,
                                translation: value.translation,
                                in: size
                            )
                        )
                    }
                    .onEnded { _ in
                        menuDragStart = nil
                    }
            )
            .onTapGesture {
                chromeSelection = .menu
                inputModel.selectedID = nil
            }
    }

    private func topBarHandle(size: CGSize) -> some View {
        let width = min(size.width * 0.6, 300)
        return HStack(spacing: 6) {
            Image(systemName: "play.fill")
            Text("Status")
            Spacer(minLength: 4)
            Text("Start")
        }
        .font(.caption.weight(.semibold))
        .foregroundStyle(.white)
        .padding(.horizontal, 10)
        .frame(width: width, height: 40)
        .background(
            RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                .fill(TMNFTheme.surfaceStrong)
        )
        .overlay(
            RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                .stroke(chromeSelection == .topBar ? TMNFTheme.accent : TMNFTheme.strokeStrong,
                        lineWidth: chromeSelection == .topBar ? 2 : 1)
        )
        .position(
            x: chrome.topBarLayout.center.x * size.width,
            y: chrome.topBarLayout.center.y * size.height
        )
        .gesture(
            DragGesture(coordinateSpace: .named("editor"))
                .onChanged { value in
                    let start = topBarDragStart ?? chrome.topBarLayout.center
                    topBarDragStart = start
                    chromeSelection = .topBar
                    inputModel.selectedID = nil
                    chrome.moveTopBar(
                        to: EditorDrag.center(
                            start: start,
                            translation: value.translation,
                            in: size
                        )
                    )
                }
                .onEnded { _ in
                    topBarDragStart = nil
                }
        )
        .onTapGesture {
            chromeSelection = .topBar
            inputModel.selectedID = nil
        }
    }
}
