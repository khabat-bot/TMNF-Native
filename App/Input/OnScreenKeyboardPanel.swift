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
        HStack(spacing: 8) {
            Image(systemName: "keyboard")
                .font(.callout)
                .foregroundStyle(.white.opacity(0.9))

            TextField("Type here…", text: $text)
                .textFieldStyle(.plain)
                .font(.callout.monospaced())
                .foregroundStyle(.white)
                .tint(Color(red: 0.48, green: 0.93, blue: 0.18))
                .textInputAutocapitalization(.never)
                .autocorrectionDisabled(true)
                .keyboardType(.asciiCapable)
                .submitLabel(.done)
                .focused($fieldFocused)
                .padding(.horizontal, 8)
                .padding(.vertical, 7)
                .background(Color.white.opacity(0.14))
                .clipShape(RoundedRectangle(cornerRadius: 8, style: .continuous))
                .overlay(
                    RoundedRectangle(cornerRadius: 8, style: .continuous)
                        .stroke(Color.white.opacity(0.24), lineWidth: 1)
                )
                .onSubmit { sendEnter() }

            keyButton("Paste") { paste() }
            keyButton("Tab") { router.tap(TmnfKeyCatalog.tab) }
            keyButton("Enter") { sendEnter() }
            keyButton("⌫") { backspace() }
            keyButton("Done", emphasized: true) { close() }

            Button {
                close()
            } label: {
                Label("Close", systemImage: "xmark.circle.fill")
                    .font(.footnote.bold())
                    .foregroundStyle(.white)
                    .padding(.horizontal, 12)
                    .padding(.vertical, 8)
                    .background(
                        RoundedRectangle(cornerRadius: 9, style: .continuous)
                            .fill(Color.red.opacity(0.78))
                    )
                    .overlay(
                        RoundedRectangle(cornerRadius: 9, style: .continuous)
                            .stroke(Color.white.opacity(0.45), lineWidth: 1.5)
                    )
            }
            .buttonStyle(.plain)
            .accessibilityLabel("Close keyboard")
        }
        .padding(8)
        .background(
            RoundedRectangle(cornerRadius: 12, style: .continuous)
                .fill(Color.black.opacity(0.82))
        )
        .overlay(
            RoundedRectangle(cornerRadius: 12, style: .continuous)
                .stroke(Color.white.opacity(0.25), lineWidth: 1)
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
                .font(.footnote.bold())
                .foregroundStyle(.white)
                .padding(.horizontal, 10)
                .padding(.vertical, 8)
                .background(
                    RoundedRectangle(cornerRadius: 8, style: .continuous)
                        .fill(emphasized ? Color.green.opacity(0.65) : Color.white.opacity(0.14))
                )
                .overlay(
                    RoundedRectangle(cornerRadius: 8, style: .continuous)
                        .stroke(Color.white.opacity(0.3), lineWidth: 1)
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
