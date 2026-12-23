import SwiftUI

/// Edit bar for the on-screen controls: drag a button to move it, change its
/// size and opacity, delete it, add a key from the catalog, or reset the
/// layout. It sits in the overlay column below the top bar, so it can never
/// cover the top bar.
struct GameEditBar: View {
    @ObservedObject var model: InputOverlayModel
    let height: CGFloat
    @State private var showKeyPicker = false

    var body: some View {
        ScrollView(.horizontal, showsIndicators: false) {
            HStack(spacing: 8) {
                if let index = model.selectedSpecIndex() {
                    let spec = model.specs[index]
                    Text(spec.label)
                        .font(.caption.bold())
                        .foregroundStyle(.white)
                        .lineLimit(1)
                        .frame(minWidth: 30)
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
                    .frame(width: 110)
                    Text("Fade")
                        .font(.caption2)
                        .foregroundStyle(.white.opacity(0.85))
                    Slider(
                        value: Binding(
                            get: { model.selectedOpacity() },
                            set: { model.setSelectedOpacity($0) }
                        ),
                        in: Double(TouchControlLimits.minOpacity)...Double(TouchControlLimits.maxOpacity)
                    )
                    .frame(width: 90)
                    barButton("Delete", tint: .red) { model.deleteSelected() }
                } else {
                    Text("Tap a button to select it. Drag it to move.")
                        .font(.caption2)
                        .foregroundStyle(.white.opacity(0.85))
                        .lineLimit(1)
                }
                barButton("+ Key", tint: .green) { showKeyPicker = true }
                barButton("Reset", tint: .gray) { model.resetLayout() }
                barButton("Done", tint: .blue) { model.setEditing(false) }
            }
            .padding(.horizontal, 8)
            .padding(.vertical, 4)
        }
        .background(
            RoundedRectangle(cornerRadius: 10, style: .continuous)
                .fill(Color.black.opacity(0.82))
        )
        .overlay(
            RoundedRectangle(cornerRadius: 10, style: .continuous)
                .stroke(Color.white.opacity(0.25), lineWidth: 1)
        )
        .sheet(isPresented: $showKeyPicker) {
            KeyPickerView { key in
                model.addKey(key)
            }
        }
    }

    private func barButton(_ title: String, tint: Color, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Text(title)
                .font(.caption2.bold())
                .foregroundStyle(.white)
                .padding(.horizontal, 8)
                .padding(.vertical, 5)
                .background(
                    RoundedRectangle(cornerRadius: 7, style: .continuous)
                        .fill(tint.opacity(0.55))
                )
                .overlay(
                    RoundedRectangle(cornerRadius: 7, style: .continuous)
                        .stroke(Color.white.opacity(0.3), lineWidth: 1)
                )
        }
        .buttonStyle(.plain)
    }
}
