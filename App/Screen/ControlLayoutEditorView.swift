import SwiftUI

/// Full-screen control layout editor.
///
/// The controls are shown in their playing positions on the same play area
/// (the pad uses normalized positions). The editor chrome is drawn as small
/// overlays at the edges so it never sits over a control for touch; the
/// header and bottom panel can be collapsed to reach a control underneath.
/// Save applies both the control draft and the chrome layout; Cancel restores
/// everything.
struct ControlLayoutEditorView: View {
    @ObservedObject var inputModel: InputOverlayModel
    @ObservedObject var chrome: GameChromeModel
    let router: GameInputRouter
    @Environment(\.dismiss) private var dismiss
    @State private var pickerMode: KeyPickerMode?
    @State private var chromeSelection: ChromeSelection?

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
            }
            .coordinateSpace(name: "editor")
            .overlay(alignment: .top) {
                if inputModel.editorChromeCollapsed {
                    collapsedToggle
                } else {
                    header
                }
            }
            .overlay(alignment: .bottom) {
                if !inputModel.editorChromeCollapsed {
                    propertyPanel(height: geo.size.height, width: geo.size.width)
                        .padding(.horizontal, 10)
                        .padding(.bottom, 10)
                }
            }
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
    }

    // MARK: Chrome handles (movable in the editor)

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
                        chromeSelection = .menu
                        inputModel.selectedID = nil
                        chrome.moveMenu(
                            to: NormalizedPoint(
                                x: value.location.x / max(1, size.width),
                                y: value.location.y / max(1, size.height)
                            )
                        )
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
                    chromeSelection = .topBar
                    inputModel.selectedID = nil
                    chrome.moveTopBar(
                        to: NormalizedPoint(
                            x: value.location.x / max(1, size.width),
                            y: value.location.y / max(1, size.height)
                        )
                    )
                }
        )
        .onTapGesture {
            chromeSelection = .topBar
            inputModel.selectedID = nil
        }
    }

    // MARK: Header and panels

    private var header: some View {
        HStack(spacing: 6) {
            Button("Cancel") {
                inputModel.cancelEditing()
                chrome.cancelEditing()
                dismiss()
            }
            .buttonStyle(.tmnfSecondary)

            Spacer(minLength: 4)

            VStack(spacing: 0) {
                Text("Edit controls")
                    .font(.subheadline.weight(.semibold))
                    .foregroundStyle(TMNFTheme.textPrimary)
                Text("Drag to move, tap to select")
                    .font(.caption2)
                    .foregroundStyle(TMNFTheme.textTertiary)
            }

            Spacer(minLength: 4)

            Button {
                inputModel.editorChromeCollapsed = true
            } label: {
                Image(systemName: "chevron.down")
            }
            .buttonStyle(.tmnfSecondary)
            .accessibilityLabel("Hide editor panel")

            Button("Save") {
                inputModel.commitEditing()
                chrome.commitEditing()
                dismiss()
            }
            .buttonStyle(.tmnfPrimary)
        }
        .padding(.horizontal, 8)
        .padding(.vertical, 4)
        .background(
            RoundedRectangle(cornerRadius: TMNFTheme.cardCorner, style: .continuous)
                .fill(TMNFTheme.surfaceStrong)
        )
        .overlay(
            RoundedRectangle(cornerRadius: TMNFTheme.cardCorner, style: .continuous)
                .stroke(TMNFTheme.stroke, lineWidth: 1)
        )
        .padding(.horizontal, 8)
        .padding(.top, 4)
    }

    private var collapsedToggle: some View {
        Button {
            inputModel.editorChromeCollapsed = false
        } label: {
            Label("Show panel", systemImage: "chevron.up")
                .font(.caption.weight(.semibold))
        }
        .buttonStyle(.tmnfSecondary)
        .padding(.top, 4)
        .accessibilityLabel("Show editor panel")
    }

    @ViewBuilder
    private func propertyPanel(height: CGFloat, width: CGFloat) -> some View {
        switch chromeSelection {
        case .menu:
            VStack(alignment: .leading, spacing: 8) {
                HStack {
                    Text("Menu button")
                        .font(.subheadline.weight(.semibold))
                        .foregroundStyle(TMNFTheme.textPrimary)
                    Spacer()
                    Button("Done") { chromeSelection = nil }
                        .buttonStyle(.tmnfSecondary)
                }
                sliderRow(
                    title: "Size",
                    value: Binding(
                        get: { Double(chrome.menuLayout.size) },
                        set: { chrome.setMenuSize(CGFloat($0)) }
                    ),
                    range: Double(GameMenuLayout.minSize)...Double(GameMenuLayout.maxSize),
                    valueText: "\(Int((min(width, height) * chrome.menuLayout.size).rounded())) pt"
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
            }
            .padding(12)
            .background(panelBackground)
        case .topBar:
            HStack(spacing: 8) {
                Text("Top bar")
                    .font(.subheadline.weight(.semibold))
                    .foregroundStyle(TMNFTheme.textPrimary)
                Spacer(minLength: 4)
                Button("Top") {
                    chrome.moveTopBar(to: NormalizedPoint(x: 0.5, y: 0.085))
                }
                .buttonStyle(.tmnfSecondary)
                Button("Bottom") {
                    chrome.moveTopBar(to: NormalizedPoint(x: 0.5, y: 0.915))
                }
                .buttonStyle(.tmnfSecondary)
                Button("Done") { chromeSelection = nil }
                    .buttonStyle(.tmnfSecondary)
            }
            .padding(12)
            .background(panelBackground)
        case .none:
            GameEditBar(
                model: inputModel,
                height: height,
                onAddKey: {
                    chromeSelection = nil
                    pickerMode = .add
                },
                onChangeKey: {
                    chromeSelection = nil
                    pickerMode = .change
                }
            )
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
                .font(.caption)
                .foregroundStyle(TMNFTheme.textSecondary)
                .frame(width: 34, alignment: .leading)
            Slider(value: value, in: range)
                .tint(TMNFTheme.accent)
            Text(valueText)
                .font(.caption.monospacedDigit())
                .foregroundStyle(TMNFTheme.textSecondary)
                .frame(width: 46, alignment: .trailing)
        }
    }

    private var panelBackground: some View {
        RoundedRectangle(cornerRadius: TMNFTheme.cardCorner, style: .continuous)
            .fill(TMNFTheme.surfaceStrong)
            .overlay(
                RoundedRectangle(cornerRadius: TMNFTheme.cardCorner, style: .continuous)
                    .stroke(TMNFTheme.stroke, lineWidth: 1)
            )
    }
}
