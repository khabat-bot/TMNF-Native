import SwiftUI
import UIKit

/// Text entry bar for the game's own text boxes (account name, password,
/// chat). It is a normal text field with the iPhone keyboard plus a row of
/// keys: Paste, Tab, Enter, Backspace, Done and a clear red Close button.
///
/// The keyboard is easy to close in four ways:
/// * the red **Close** button on the bar,
/// * the green **Done** key,
/// * a tap on the game area outside the bar,
/// * the Return key (sends Enter, then closes).
///
/// Typed text goes to the game through `GameInputRouter.sendText` (one
/// `inputText` event per change). Removed characters send Backspace key events.
struct OnScreenKeyboardPanel: View {
    @Binding var text: String
    let router: GameInputRouter
    let onDismiss: () -> Void

    @FocusState private var fieldFocused: Bool
    /// Text already reported to the router, so only changes are sent.
    @State private var sentText = ""

    var body: some View {
        VStack(spacing: 8) {
            HStack(spacing: 8) {
                Image(systemName: "keyboard")
                    .font(.callout)
                    .foregroundStyle(TMNFTheme.textSecondary)

                TextField("Type here…", text: $text)
                    .textFieldStyle(.plain)
                    .font(.callout.monospaced())
                    .foregroundStyle(TMNFTheme.textPrimary)
                    .tint(TMNFTheme.accent)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled(true)
                    .keyboardType(.asciiCapable)
                    .submitLabel(.done)
                    .focused($fieldFocused)
                    .padding(.horizontal, 10)
                    .frame(minHeight: TMNFTheme.minTap - 8)
                    .background(
                        RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                            .fill(TMNFTheme.surface)
                    )
                    .overlay(
                        RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                            .stroke(TMNFTheme.stroke, lineWidth: 1)
                    )
                    .onSubmit {
                        sendEnter()
                        close()
                    }

                Button {
                    close()
                } label: {
                    Label("Close", systemImage: "xmark.circle.fill")
                        .font(.footnote.weight(.semibold))
                        .foregroundStyle(.white)
                        .padding(.horizontal, 10)
                        .frame(minHeight: TMNFTheme.minTap)
                        .background(
                            RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                                .fill(TMNFTheme.danger.opacity(0.85))
                        )
                }
                .buttonStyle(.plain)
                .accessibilityLabel("Close keyboard")
            }

            ScrollView(.horizontal, showsIndicators: false) {
                HStack(spacing: 6) {
                    keyButton("Paste") { paste() }
                    keyButton("Tab") { router.tap(TmnfKeyCatalog.tab) }
                    keyButton("Enter") { sendEnter() }
                    keyButton("⌫") { backspace() }
                    keyButton("Done", emphasized: true) { close() }
                }
            }
        }
        .padding(10)
        .background(
            RoundedRectangle(cornerRadius: TMNFTheme.cardCorner, style: .continuous)
                .fill(TMNFTheme.surfaceStrong)
        )
        .overlay(
            RoundedRectangle(cornerRadius: TMNFTheme.cardCorner, style: .continuous)
                .stroke(TMNFTheme.stroke, lineWidth: 1)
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
    }

    // MARK: Key visuals

    @ViewBuilder
    private func keyButton(_ title: String, emphasized: Bool = false, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Text(title)
                .font(.footnote.weight(.semibold))
                .foregroundStyle(.white)
                .padding(.horizontal, 12)
                .frame(minHeight: TMNFTheme.minTap - 8)
                .background(
                    RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                        .fill(emphasized ? TMNFTheme.success.opacity(0.75) : TMNFTheme.surface)
                )
                .overlay(
                    RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                        .stroke(emphasized ? TMNFTheme.success.opacity(0.6) : TMNFTheme.stroke, lineWidth: 1)
                )
        }
        .buttonStyle(.plain)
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
