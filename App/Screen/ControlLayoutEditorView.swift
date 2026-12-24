import SwiftUI

/// Full-screen control layout editor.
///
/// The controls are shown in their playing positions on the play area. The
/// editor's own views are small, movable cards: the header at the top and the
/// edit panel at the bottom can both be dragged away (with a drag grip) so a
/// control under them can always be picked and moved. Their positions are
/// saved with the chrome layout. Save applies the drafts; Cancel restores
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

                if inputModel.editorChromeCollapsed {
                    collapsedToggle(size: geo.size)
                } else {
                    headerView(size: geo.size)
                    panelView(size: geo.size)
                }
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
    }

    // MARK: Movable editor chrome

    private func headerView(size: CGSize) -> some View {
        let headerSize = EditorChromeMetrics.headerSize
        return HStack(spacing: 2) {
            dragGrip()
                .gesture(
                    DragGesture(coordinateSpace: .named("editor"))
                        .onChanged { value in
                            moveCenter(
                                to: value.location,
                                area: size,
                                itemSize: headerSize,
                                apply: { chrome.moveEditorHeader(to: $0) }
                            )
                        }
                )

            Button {
                inputModel.cancelEditing()
                chrome.cancelEditing()
                dismiss()
            } label: {
                Image(systemName: "xmark")
                    .font(.caption.weight(.bold))
                    .foregroundStyle(TMNFTheme.danger)
                    .frame(width: 38, height: 38)
            }
            .buttonStyle(.plain)
            .accessibilityLabel("Cancel")

            Text("Edit")
                .font(.caption.weight(.semibold))
                .foregroundStyle(TMNFTheme.textPrimary)
                .lineLimit(1)
                .frame(maxWidth: .infinity)

            Button {
                inputModel.editorChromeCollapsed = true
            } label: {
                Image(systemName: "chevron.down")
                    .font(.caption.weight(.bold))
                    .foregroundStyle(TMNFTheme.textSecondary)
                    .frame(width: 38, height: 38)
            }
            .buttonStyle(.plain)
            .accessibilityLabel("Hide editor panel")

            Button {
                inputModel.commitEditing()
                chrome.commitEditing()
                dismiss()
            } label: {
                Image(systemName: "checkmark")
                    .font(.caption.weight(.bold))
                    .foregroundStyle(.white)
                    .frame(width: 38, height: 38)
                    .background(
                        RoundedRectangle(cornerRadius: 8, style: .continuous)
                            .fill(TMNFTheme.accent)
                    )
            }
            .buttonStyle(.plain)
            .accessibilityLabel("Save")
        }
        .padding(.horizontal, 4)
        .frame(width: headerSize.width, height: headerSize.height)
        .background(panelBackground)
        .position(
            x: chrome.editorChrome.headerCenter.x * size.width,
            y: chrome.editorChrome.headerCenter.y * size.height
        )
    }

    private func panelView(size: CGSize) -> some View {
        let panelSize = EditorChromeMetrics.panelSize
        return VStack(spacing: 0) {
            HStack {
                Spacer()
                dragGrip(width: 44)
                Spacer()
            }
            .contentShape(Rectangle())
            .gesture(
                DragGesture(coordinateSpace: .named("editor"))
                    .onChanged { value in
                        moveCenter(
                            to: value.location,
                            area: size,
                            itemSize: panelSize,
                            apply: { chrome.moveEditorPanel(to: $0) }
                        )
                    }
            )

            propertyPanel(height: size.height)
        }
        .frame(width: panelSize.width, height: panelSize.height)
        .background(panelBackground)
        .position(
            x: chrome.editorChrome.panelCenter.x * size.width,
            y: chrome.editorChrome.panelCenter.y * size.height
        )
    }

    private func collapsedToggle(size: CGSize) -> some View {
        Button {
            inputModel.editorChromeCollapsed = false
        } label: {
            Label("Show panel", systemImage: "chevron.up")
                .font(.caption2.weight(.semibold))
                .foregroundStyle(TMNFTheme.textPrimary)
                .padding(.horizontal, 8)
                .frame(width: EditorChromeMetrics.collapsedSize.width,
                       height: EditorChromeMetrics.collapsedSize.height)
                .background(panelBackground)
        }
        .buttonStyle(.plain)
        .accessibilityLabel("Show editor panel")
        .position(
            x: chrome.editorChrome.headerCenter.x * size.width,
            y: chrome.editorChrome.headerCenter.y * size.height
        )
    }

    private func dragGrip(width: CGFloat = 26) -> some View {
        Image(systemName: "line.3.horizontal")
            .font(.caption.weight(.bold))
            .foregroundStyle(TMNFTheme.textSecondary)
            .frame(width: width, height: 38)
            .contentShape(Rectangle())
    }

    private func moveCenter(
        to location: CGPoint,
        area: CGSize,
        itemSize: CGSize,
        apply: (NormalizedPoint) -> Void
    ) {
        let raw = NormalizedPoint(x: location.x / max(1, area.width), y: location.y / max(1, area.height))
        apply(EditorChromeMetrics.clampCenter(raw, size: itemSize, in: area))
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

    // MARK: Bottom property panel content

    @ViewBuilder
    private func propertyPanel(height: CGFloat) -> some View {
        switch chromeSelection {
        case .menu:
            VStack(alignment: .leading, spacing: 4) {
                HStack {
                    Text("Menu button")
                        .font(.caption.weight(.semibold))
                        .foregroundStyle(TMNFTheme.textPrimary)
                    Spacer()
                    Button("Done") { chromeSelection = nil }
                        .font(.caption.weight(.semibold))
                        .foregroundStyle(TMNFTheme.accent)
                        .buttonStyle(.plain)
                }
                compactSlider(
                    title: "Size",
                    value: Binding(
                        get: { Double(chrome.menuLayout.size) },
                        set: { chrome.setMenuSize(CGFloat($0)) }
                    ),
                    range: Double(GameMenuLayout.minSize)...Double(GameMenuLayout.maxSize),
                    valueText: "\(Int(chrome.menuLayout.size * 100))%"
                )
                compactSlider(
                    title: "Fade",
                    value: Binding(
                        get: { Double(chrome.menuLayout.opacity) },
                        set: { chrome.setMenuOpacity(CGFloat($0)) }
                    ),
                    range: Double(GameMenuLayout.minOpacity)...Double(GameMenuLayout.maxOpacity),
                    valueText: "\(Int((chrome.menuLayout.opacity * 100).rounded()))%"
                )
            }
            .padding(.horizontal, 10)
            .padding(.bottom, 8)
        case .topBar:
            HStack(spacing: 6) {
                Text("Top bar")
                    .font(.caption.weight(.semibold))
                    .foregroundStyle(TMNFTheme.textPrimary)
                Spacer(minLength: 2)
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
            .padding(.horizontal, 10)
            .padding(.bottom, 8)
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

    private func compactSlider(
        title: String,
        value: Binding<Double>,
        range: ClosedRange<Double>,
        valueText: String
    ) -> some View {
        HStack(spacing: 6) {
            Text(title)
                .font(.caption2)
                .foregroundStyle(TMNFTheme.textSecondary)
                .frame(width: 26, alignment: .leading)
            Slider(value: value, in: range)
                .tint(TMNFTheme.accent)
                .frame(height: 24)
            Text(valueText)
                .font(.caption2.monospacedDigit())
                .foregroundStyle(TMNFTheme.textSecondary)
                .frame(width: 34, alignment: .trailing)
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
