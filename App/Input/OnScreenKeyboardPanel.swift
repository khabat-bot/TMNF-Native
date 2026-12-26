import SwiftUI
import UIKit

/// Text entry bar for the game's own text boxes (account name, password,
/// chat). It is a normal text field with the iPhone keyboard plus a row of
/// keys: Paste, Tab, Enter, Backspace, Done and a red Close button. The keys
/// use the same theme colours, corners, font and 44 pt size as the other
/// on-screen controls, and the same keys (Paste, Tab, Enter, Backspace, Done)
/// can be added as custom on-screen buttons from the controls menu / key
/// picker.
///
/// The keyboard is easy to close in four ways:
/// * the red **Close** button on the bar,
/// * the green **Done** key (also the catalog Done key),
/// * a tap on the game area outside the bar,
/// * the Return key (sends Enter, then closes).
///
/// Typed text goes to the game through `GameInputRouter.sendText` (one
/// `inputText` event per change). Removed characters send Backspace key events.
struct OnScreenKeyboardPanel: View {
    @Binding var text: String
    let router: GameInputRouter
    /// Current panel position (fractions of the free travel between bars).
    let position: KeyboardPanelPosition
    /// Travel in points for x/y = 0...1, for dragging the grip.
    let xRange: CGFloat
    let yRange: CGFloat
    let onMove: (KeyboardPanelPosition) -> Void
    let onDismiss: () -> Void

    @FocusState private var fieldFocused: Bool
    /// Text already reported to the router, so only changes are sent.
    @State private var sentText = ""
    @State private var dragStart: KeyboardPanelPosition?

    init(
        text: Binding<String>,
        router: GameInputRouter,
        position: KeyboardPanelPosition = .defaultPosition,
        xRange: CGFloat = 1,
        yRange: CGFloat = 1,
        onMove: @escaping (KeyboardPanelPosition) -> Void = { _ in },
        onDismiss: @escaping () -> Void
    ) {
        self._text = text
        self.router = router
        self.position = position
        self.xRange = xRange
        self.yRange = yRange
        self.onMove = onMove
        self.onDismiss = onDismiss
    }

    var body: some View {
        VStack(spacing: 6) {
            HStack(spacing: 8) {
                Image(systemName: "line.3.horizontal")
                    .font(.subheadline.weight(.bold))
                    .foregroundStyle(TMNFTheme.textSecondary)
                    .frame(width: 28, height: TMNFTheme.minTap)
                    .contentShape(Rectangle())
                    .gesture(
                        DragGesture(minimumDistance: 0)
                            .onChanged { value in
                                let start = dragStart ?? position
                                if dragStart == nil { dragStart = start }
                                let nx = start.x + value.translation.width / max(1, xRange)
                                let ny = start.y + value.translation.height / max(1, yRange)
                                onMove(KeyboardPanelPosition(x: nx, y: ny).clamped())
                            }
                            .onEnded { _ in
                                dragStart = nil
                            }
                    )
                    .accessibilityLabel("Move keyboard")

                Image(systemName: "keyboard")
                    .font(.subheadline.weight(.semibold))
                    .foregroundStyle(TMNFTheme.textSecondary)

                TextField("Type here…", text: $text)
                    .textFieldStyle(.plain)
                    .font(.subheadline.monospaced())
                    .foregroundStyle(TMNFTheme.textPrimary)
                    .tint(TMNFTheme.accent)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled(true)
                    .keyboardType(.asciiCapable)
                    .submitLabel(.done)
                    .focused($fieldFocused)
                    .padding(.horizontal, 10)
                    .frame(minHeight: TMNFTheme.minTap)
                    .background(
                        RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                            .fill(TMNFTheme.surface)
                    )
                    .overlay(
                        RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                            .stroke(TMNFTheme.strokeStrong, lineWidth: 1)
                    )
                    .onSubmit {
                        sendEnter()
                        close()
                    }

                Button {
                    close()
                } label: {
                    Label("Close", systemImage: "xmark.circle.fill")
                        .font(.subheadline.weight(.semibold))
                        .foregroundStyle(.white)
                        .padding(.horizontal, 12)
                        .frame(minHeight: TMNFTheme.minTap)
                        .background(
                            RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                                .fill(TMNFTheme.danger.opacity(0.85))
                        )
                        .overlay(
                            RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                                .stroke(TMNFTheme.danger.opacity(0.95), lineWidth: 1)
                        )
                }
                .buttonStyle(.plain)
                .accessibilityLabel("Close keyboard")
            }

            ScrollView(.horizontal, showsIndicators: false) {
                HStack(spacing: 8) {
                    keyButton(TmnfKeyCatalog.paste.label, systemImage: "doc.on.clipboard") { paste() }
                    keyButton(TmnfKeyCatalog.tab.label) { router.tap(TmnfKeyCatalog.tab) }
                    keyButton(TmnfKeyCatalog.enter.label) { sendEnter() }
                    keyButton(TmnfKeyCatalog.backspace.label) { backspace() }
                    keyButton(TmnfKeyCatalog.done.label, systemImage: "checkmark", emphasized: true) { close() }
                }
                .padding(.vertical, 1)
            }
            .frame(maxWidth: .infinity, alignment: .leading)
        }
        .padding(8)
        .background(
            RoundedRectangle(cornerRadius: TMNFTheme.cardCorner, style: .continuous)
                .fill(TMNFTheme.surfaceStrong)
        )
        .overlay(
            RoundedRectangle(cornerRadius: TMNFTheme.cardCorner, style: .continuous)
                .stroke(TMNFTheme.strokeStrong, lineWidth: 1)
        )
        .onAppear {
            sentText = ""
            DispatchQueue.main.async {
                fieldFocused = true
            }
        }
        .onChange(of: text) { newValue in
            sync(newValue)
        }
        .onReceive(NotificationCenter.default.publisher(for: .onScreenKeyboardDone)) { _ in
            close()
        }
    }

    // MARK: Key visuals

    /// One keyboard key, styled like the other on-screen controls: the same
    /// theme colours, corners, semibold font and 44 pt touch target.
    @ViewBuilder
    private func keyButton(
        _ title: String,
        systemImage: String? = nil,
        emphasized: Bool = false,
        action: @escaping () -> Void
    ) -> some View {
        Button(action: action) {
            HStack(spacing: 4) {
                if let systemImage = systemImage {
                    Image(systemName: systemImage)
                        .font(.subheadline.weight(.semibold))
                }
                Text(title)
                    .font(.subheadline.weight(.semibold))
                    .lineLimit(1)
            }
            .foregroundStyle(.white)
            .padding(.horizontal, 12)
            .frame(minWidth: 56, minHeight: TMNFTheme.minTap)
            .background(
                RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                    .fill(emphasized ? TMNFTheme.success.opacity(0.8) : TMNFTheme.surface)
            )
            .overlay(
                RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                    .stroke(emphasized ? TMNFTheme.success.opacity(0.9) : TMNFTheme.strokeStrong,
                            lineWidth: 1)
            )
        }
        .buttonStyle(.plain)
        .accessibilityLabel(title)
    }

    // MARK: Text sync

    /// Sends only the change: new text goes out as `inputText`, removed
    /// characters go out as Backspace key events.
    private func sync(_ newValue: String) {
        let old = Array(sentText)
        let new = Array(newValue)
        var prefix = 0
        while prefix < old.count && prefix < new.count && old[prefix] == new[prefix] {
            prefix += 1
        }
        let removed = old.count - prefix
        if removed > 0 {
            for _ in 0..<removed {
                router.tap(TmnfKeyCatalog.backspace)
            }
        }
        if prefix < new.count {
            router.sendText(String(new[prefix...]))
        }
        sentText = newValue
    }

    private func paste() {
        guard let pasted = UIPasteboard.general.string, !pasted.isEmpty else { return }
        let singleLine = pasted
            .replacingOccurrences(of: "\r", with: "")
            .replacingOccurrences(of: "\n", with: " ")
        text += singleLine
    }

    private func sendEnter() {
        router.tap(TmnfKeyCatalog.enter)
    }

    private func backspace() {
        if text.isEmpty {
            router.tap(TmnfKeyCatalog.backspace)
        } else {
            text.removeLast()
        }
    }

    private func close() {
        fieldFocused = false
        onDismiss()
    }
}
