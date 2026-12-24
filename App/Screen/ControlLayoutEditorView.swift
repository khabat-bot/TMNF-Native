import SwiftUI

/// Full-screen control layout editor.
///
/// The controls are shown in their playing positions on the same play area
/// (the pad uses normalized positions). The editor's header and bottom bar
/// sit outside the pad, so nothing moves when a button is selected. Save
/// applies the layout; Cancel restores the layout that was there before.
struct ControlLayoutEditorView: View {
    @ObservedObject var inputModel: InputOverlayModel
    let router: GameInputRouter
    @Environment(\.dismiss) private var dismiss
    @State private var pickerMode: KeyPickerMode?

    private enum KeyPickerMode: String, Identifiable {
        case add
        case change
        var id: String { rawValue }
    }

    var body: some View {
        GeometryReader { geo in
            ZStack {
                Color.black.ignoresSafeArea()

                ControlPadRepresentable(model: inputModel, router: router)

                VStack(spacing: 8) {
                    header

                    Spacer(minLength: 0)

                    GameEditBar(
                        model: inputModel,
                        height: geo.size.height,
                        onAddKey: { pickerMode = .add },
                        onChangeKey: { pickerMode = .change }
                    )
                }
                .padding(.horizontal, 10)
                .padding(.top, 6)
                .padding(.bottom, 10)
            }
        }
        .preferredColorScheme(.dark)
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

    private var header: some View {
        HStack(spacing: 8) {
            Button("Cancel") {
                inputModel.cancelEditing()
                dismiss()
            }
            .buttonStyle(.tmnfSecondary)

            Spacer(minLength: 4)

            VStack(spacing: 1) {
                Text("Edit controls")
                    .font(.headline)
                    .foregroundStyle(TMNFTheme.textPrimary)
                Text("Drag to move, tap to select")
                    .font(.caption)
                    .foregroundStyle(TMNFTheme.textTertiary)
            }

            Spacer(minLength: 4)

            Button("Save") {
                inputModel.commitEditing()
                dismiss()
            }
            .buttonStyle(.tmnfPrimary)
        }
        .padding(.vertical, 4)
        .padding(.horizontal, 4)
        .background(
            RoundedRectangle(cornerRadius: TMNFTheme.cardCorner, style: .continuous)
                .fill(TMNFTheme.surfaceStrong)
        )
        .overlay(
            RoundedRectangle(cornerRadius: TMNFTheme.cardCorner, style: .continuous)
                .stroke(TMNFTheme.stroke, lineWidth: 1)
        )
    }
}
