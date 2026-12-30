import SwiftUI
import UIKit

// 0.16.72: the TMNF launcher's real window.
//
// The C Win32 layer keeps running the launcher's own MFC dialogs and exports
// the active dialog's layout. This view renders that dialog as the classic
// Windows window it is (title bar, dialog face, the launcher's own bitmap
// image, buttons, check boxes, combo boxes, edits, tabs and property pages)
// and sends taps and typed text back to the matching Win32 controls. The
// launcher's own code validates, saves and hands off to TmForever.exe.

struct LauncherDialogView: View {
    let snapshot: LauncherSnapshot
    let onButton: (LauncherControl) -> Void
    let onSelect: (LauncherControl, Int) -> Void
    let onText: (LauncherControl, String) -> Void
    let onTrack: (LauncherControl, Int) -> Void
    let onImage: (LauncherControl) -> UIImage?

    @State private var editTarget: LauncherControl?
    @State private var editText = ""
    @State private var openComboHWND: UInt32?
    @State private var dragActive = false
    @State private var dragStartedOnCombo = false
    @State private var trackDrag: TrackDrag?

    private struct TrackDrag {
        let hwnd: UInt32
        var value: Int
    }

    var body: some View {
        ZStack {
            Color.black
            if let dialog = snapshot.activeDialog {
                let layout = LauncherWindowLayout(snapshot: snapshot, dialog: dialog)
                VStack(spacing: 0) {
                    if let target = editTarget {
                        LauncherTextEntryBar(
                            title: entryTitle(for: target, in: layout),
                            text: Binding(get: { editText }, set: { newValue in
                                editText = newValue
                                onText(target, newValue)
                            }),
                            isPassword: target.isPassword,
                            keyboardType: keyboardType(for: target, in: layout),
                            onDone: endEditing
                        )
                        .padding(.horizontal, 12)
                        .padding(.vertical, 4)
                    }
                    GeometryReader { geo in
                        let transform = LauncherCanvasTransform(available: geo.size,
                                                                windowSize: layout.windowSize)
                        canvas(layout: layout, transform: transform, available: geo.size)
                    }
                }
            }
        }
        .background(Color.black)
        .onChange(of: snapshot.activeDialog?.hwnd) { _ in
            resetInteraction()
        }
        .onDisappear {
            endEditing()
        }
    }

    // MARK: Canvas

    @ViewBuilder
    private func canvas(layout: LauncherWindowLayout, transform: LauncherCanvasTransform,
                        available: CGSize) -> some View {
        let image = LauncherWindowRenderer.render(
            layout: layout,
            onImage: onImage,
            focusedEdit: editTarget.map { (hwnd: $0.hwnd, text: editText) },
            trackOverride: trackDrag.map { (hwnd: $0.hwnd, value: $0.value) }
        )
        let shown = layout.windowSize
        ZStack {
            Color.black
            Image(uiImage: image)
                .resizable()
                .interpolation(.high)
                .frame(width: shown.width * transform.scale,
                       height: shown.height * transform.scale)
                .position(x: transform.origin.x + shown.width * transform.scale / 2,
                          y: transform.origin.y + shown.height * transform.scale / 2)
        }
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        .contentShape(Rectangle())
        .gesture(
            DragGesture(minimumDistance: 0, coordinateSpace: .local)
                .onChanged { value in
                    handleDragChanged(value.location, layout: layout, transform: transform)
                }
                .onEnded { value in
                    handleDragEnded(value.location, layout: layout, transform: transform)
                }
        )
        .overlay {
            if let combo = openComboPlaced(layout: layout) {
                comboPopup(combo, layout: layout, transform: transform, available: available)
            }
        }
    }

    // MARK: Touch handling

    private func handleDragChanged(_ location: CGPoint, layout: LauncherWindowLayout,
                                   transform: LauncherCanvasTransform) {
        let point = transform.logicalPoint(for: location)
        if !dragActive {
            dragActive = true
            dragStartedOnCombo = openComboHWND != nil
            guard point.x >= 0, point.y >= 0,
                  point.x <= layout.windowSize.width, point.y <= layout.windowSize.height else { return }
            if dragStartedOnCombo { return }
            if let hit = layout.interactiveControl(at: point),
               hit.control.kind == "trackbar", hit.control.isEnabled {
                updateTrack(hit, point: point, layout: layout)
            }
            return
        }
        if let drag = trackDrag,
           let placed = layout.placedControl(hwnd: drag.hwnd) {
            updateTrack(placed, point: point, layout: layout)
        }
    }

    private func handleDragEnded(_ location: CGPoint, layout: LauncherWindowLayout,
                                 transform: LauncherCanvasTransform) {
        dragActive = false
        if dragStartedOnCombo {
            dragStartedOnCombo = false
            return
        }
        if let drag = trackDrag {
            if let placed = layout.placedControl(hwnd: drag.hwnd) {
                updateTrack(placed, point: transform.logicalPoint(for: location), layout: layout)
            }
            trackDrag = nil
            return
        }
        let point = transform.logicalPoint(for: location)
        guard point.x >= 0, point.y >= 0,
              point.x <= layout.windowSize.width, point.y <= layout.windowSize.height else {
            endEditingIfNeeded()
            openComboHWND = nil
            return
        }
        if layout.closeRect.contains(point) {
            endEditingIfNeeded()
            openComboHWND = nil
            if let close = layout.closeButton, close.isEnabled { onButton(close) }
            return
        }
        if let (tab, index) = layout.tabIndex(at: point) {
            endEditingIfNeeded()
            openComboHWND = nil
            if tab.control.isEnabled && index != tab.selectedIndex {
                onSelect(tab.control, index)
            }
            return
        }
        guard let hit = layout.interactiveControl(at: point) else {
            endEditingIfNeeded()
            openComboHWND = nil
            return
        }
        let control = hit.control
        switch control.kind {
        case "edit":
            openComboHWND = nil
            if editTarget?.hwnd == control.hwnd {
                // Tapping the active edit again keeps the keyboard open.
            } else if control.isEnabled {
                beginEditing(control)
            }
        case "combo":
            endEditingIfNeeded()
            if control.isEnabled && !control.items.isEmpty {
                openComboHWND = (openComboHWND == control.hwnd) ? nil : control.hwnd
            }
        case "button", "checkbox", "radio":
            endEditingIfNeeded()
            openComboHWND = nil
            if control.isEnabled { onButton(control) }
        case "trackbar":
            endEditingIfNeeded()
            // Handled by the drag state; a plain tap also updates the value.
            if control.isEnabled && trackDrag == nil {
                updateTrack(hit, point: point, layout: layout)
                trackDrag = nil
            }
        default:
            endEditingIfNeeded()
        }
    }

    private func updateTrack(_ placed: LauncherPlacedControl, point: CGPoint,
                             layout: LauncherWindowLayout) {
        let control = placed.control
        let minValue = min(control.min, control.max)
        let maxValue = max(control.min, control.max)
        guard maxValue > minValue else { return }
        let inset = LauncherMetrics.sliderThumbWidth / 2
        let trackWidth = max(placed.rect.width - LauncherMetrics.sliderThumbWidth, 1)
        let x = min(max(point.x - (placed.rect.minX + inset), 0), trackWidth)
        let fraction = x / trackWidth
        let value = minValue + Int((CGFloat(maxValue - minValue) * fraction).rounded())
        if trackDrag?.hwnd != control.hwnd {
            trackDrag = TrackDrag(hwnd: control.hwnd, value: value)
            onTrack(control, value)
        } else if trackDrag?.value != value {
            if var drag = trackDrag {
                drag.value = value
                trackDrag = drag
            }
            onTrack(control, value)
        }
        _ = layout
    }

    private func openComboPlaced(layout: LauncherWindowLayout) -> LauncherPlacedControl? {
        guard let hwnd = openComboHWND else { return nil }
        return layout.placedControl(hwnd: hwnd)
    }

    // MARK: Combo popup

    @ViewBuilder
    private func comboPopup(_ placed: LauncherPlacedControl,
                            layout: LauncherWindowLayout,
                            transform: LauncherCanvasTransform,
                            available: CGSize) -> some View {
        let control = placed.control
        let fieldRect = transform.viewRect(for: layout.comboFieldRect(placed.rect))
        let scaledFontSize = max(11, min(15, 11 * transform.scale))
        let font = UIFont.systemFont(ofSize: scaledFontSize)
        let rowHeight = max(22, LauncherMetrics.listRowHeight * transform.scale)
        let textWidth = control.items.reduce(CGFloat(0)) { partial, item in
            max(partial, (item as NSString).size(withAttributes: [.font: font]).width)
        }
        let maxWidth = max(available.width - 8, 120)
        let width = min(max(fieldRect.width, textWidth + 22), maxWidth)
        let maxHeight = max(available.height - 12, rowHeight * 2)
        let height = min(CGFloat(control.items.count) * rowHeight + 2, maxHeight)
        let x = min(max(fieldRect.minX, 4), max(available.width - width - 4, 4))
        let below = fieldRect.maxY + 1
        let y = below + height > available.height - 4
            ? max(4, fieldRect.minY - height - 1)
            : below
        ZStack(alignment: .topLeading) {
            Color.clear
                .contentShape(Rectangle())
                .onTapGesture { openComboHWND = nil }
            ScrollView {
                VStack(spacing: 0) {
                    ForEach(Array(control.items.enumerated()), id: \.offset) { index, item in
                        Button {
                            openComboHWND = nil
                            onSelect(control, index)
                        } label: {
                            Text(item.isEmpty ? " " : item)
                                .font(.system(size: scaledFontSize))
                                .foregroundStyle(index == control.sel ? Color.white : Color.black)
                                .lineLimit(1)
                                .frame(maxWidth: .infinity, alignment: .leading)
                                .padding(.horizontal, 6)
                                .frame(height: rowHeight)
                                .background(index == control.sel ? Color(red: 0.19, green: 0.42, blue: 0.78)
                                                                 : Color.white)
                        }
                        .buttonStyle(.plain)
                    }
                }
            }
            .frame(width: width, height: height)
            .background(Color.white)
            .overlay(Rectangle().stroke(Color(white: 0.35), lineWidth: 1))
            .position(x: x + width / 2, y: y + height / 2)
        }
        .frame(width: available.width, height: available.height)
    }

    // MARK: Text entry

    private func beginEditing(_ control: LauncherControl) {
        openComboHWND = nil
        editText = control.text
        editTarget = control
    }

    private func endEditingIfNeeded() {
        if editTarget != nil { endEditing() }
    }

    private func endEditing() {
        editTarget = nil
        editText = ""
        UIApplication.shared.sendAction(#selector(UIResponder.resignFirstResponder),
                                        to: nil, from: nil, for: nil)
    }

    private func resetInteraction() {
        dragActive = false
        dragStartedOnCombo = false
        trackDrag = nil
        openComboHWND = nil
        endEditing()
    }

    private func entryTitle(for control: LauncherControl, in layout: LauncherWindowLayout) -> String {
        if let label = layout.label(for: control)?.trimmingCharacters(in: .whitespacesAndNewlines),
           !label.isEmpty {
            return label
        }
        return control.isPassword ? "Password" : "Edit"
    }

    private func keyboardType(for control: LauncherControl,
                              in layout: LauncherWindowLayout) -> UIKeyboardType {
        let label = entryTitle(for: control, in: layout).lowercased()
        if label.contains("parental") || label.contains("kbps") || label.contains("port")
            || (label.contains("network") && !label.contains("url") && !label.contains("password")) {
            return .numberPad
        }
        return .default
    }
}

/// Input bar shown above the launcher window while editing a Win32 edit
/// control. It stays at the top above the iPhone keyboard; Done, Return and a
/// tap anywhere outside the edit dismiss the keyboard.
private struct LauncherTextEntryBar: View {
    let title: String
    @Binding var text: String
    let isPassword: Bool
    let keyboardType: UIKeyboardType
    let onDone: () -> Void

    @FocusState private var focused: Bool

    var body: some View {
        HStack(spacing: 10) {
            VStack(alignment: .leading, spacing: 1) {
                Text(title)
                    .font(.caption.weight(.semibold))
                    .foregroundStyle(TMNFTheme.textSecondary)
                    .lineLimit(1)
                field
                    .font(.subheadline.monospaced())
                    .foregroundStyle(TMNFTheme.textPrimary)
                    .tint(TMNFTheme.accent)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled(true)
                    .keyboardType(keyboardType)
                    .submitLabel(.done)
                    .focused($focused)
                    .onSubmit { onDone() }
                    .padding(.horizontal, 10)
                    .frame(minHeight: 34)
                    .background(
                        RoundedRectangle(cornerRadius: 8, style: .continuous)
                            .fill(TMNFTheme.surface)
                    )
                    .overlay(
                        RoundedRectangle(cornerRadius: 8, style: .continuous)
                            .stroke(TMNFTheme.strokeStrong, lineWidth: 1)
                    )
            }
            Button {
                onDone()
            } label: {
                Label("Done", systemImage: "checkmark")
                    .font(.subheadline.weight(.semibold))
                    .foregroundStyle(.white)
                    .padding(.horizontal, 14)
                    .frame(minHeight: TMNFTheme.minTap)
                    .background(
                        RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                            .fill(TMNFTheme.success.opacity(0.85))
                    )
                    .overlay(
                        RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                            .stroke(TMNFTheme.success, lineWidth: 1)
                    )
            }
            .buttonStyle(.plain)
            .accessibilityIdentifier("launcher.keyboard.done")
        }
        .padding(.horizontal, 10)
        .padding(.vertical, 4)
        .background(
            RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                .fill(TMNFTheme.surfaceStrong)
        )
        .overlay(
            RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                .stroke(TMNFTheme.strokeStrong, lineWidth: 1)
        )
        .onAppear {
            DispatchQueue.main.async { focused = true }
        }
        .onDisappear {
            focused = false
        }
    }

    @ViewBuilder
    private var field: some View {
        if isPassword {
            SecureField("", text: $text)
        } else {
            TextField("", text: $text)
        }
    }
}
