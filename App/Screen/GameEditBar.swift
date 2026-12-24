import SwiftUI

/// Bottom editor bar shown on the control layout editor page. It never
/// scrolls: the selected control's label, size, opacity and actions sit in
/// two compact rows. The play screen is never shifted by this bar.
struct GameEditBar: View {
    @ObservedObject var model: InputOverlayModel
    let height: CGFloat
    let onAddKey: () -> Void
    let onChangeKey: () -> Void

    var body: some View {
        VStack(spacing: 8) {
            if let index = model.selectedSpecIndex() {
                let spec = model.specs[index]
                HStack(spacing: 8) {
                    Text(spec.label)
                        .font(.subheadline.weight(.semibold))
                        .foregroundStyle(TMNFTheme.textPrimary)
                        .lineLimit(1)
                        .padding(.horizontal, 10)
                        .frame(minHeight: 36)
                        .background(
                            RoundedRectangle(cornerRadius: 10, style: .continuous)
                                .fill(TMNFTheme.surface)
                        )

                    Spacer(minLength: 4)

                    Button("Change key") { onChangeKey() }
                        .buttonStyle(.tmnfSecondary)

                    Button("Delete") { model.deleteSelected() }
                        .buttonStyle(.tmnfDestructive)
                }

                HStack(spacing: 8) {
                    Text("Size")
                        .font(.caption)
                        .foregroundStyle(TMNFTheme.textSecondary)
                        .frame(width: 34, alignment: .leading)
                    Slider(
                        value: Binding(
                            get: { model.selectedSizePoints(height: height) },
                            set: { model.setSelectedSizePoints($0, height: height) }
                        ),
                        in: Double(TouchControlLimits.minSide)...Double(TouchControlLimits.maxSide)
                    )
                    .tint(TMNFTheme.accent)
                    Text("\(Int(model.selectedSizePoints(height: height).rounded())) pt")
                        .font(.caption.monospacedDigit())
                        .foregroundStyle(TMNFTheme.textSecondary)
                        .frame(width: 42, alignment: .trailing)
                }

                HStack(spacing: 8) {
                    Text("Fade")
                        .font(.caption)
                        .foregroundStyle(TMNFTheme.textSecondary)
                        .frame(width: 34, alignment: .leading)
                    Slider(
                        value: Binding(
                            get: { model.selectedOpacity() },
                            set: { model.setSelectedOpacity($0) }
                        ),
                        in: Double(TouchControlLimits.minOpacity)...Double(TouchControlLimits.maxOpacity)
                    )
                    .tint(TMNFTheme.accent)
                    Text("\(Int((model.selectedOpacity() * 100).rounded()))%")
                        .font(.caption.monospacedDigit())
                        .foregroundStyle(TMNFTheme.textSecondary)
                        .frame(width: 42, alignment: .trailing)
                }
            } else {
                Text("Tap a control to select it. Drag it to move it on the play area.")
                    .font(.footnote)
                    .foregroundStyle(TMNFTheme.textSecondary)
                    .frame(maxWidth: .infinity, alignment: .leading)
            }

            HStack(spacing: 8) {
                Button {
                    onAddKey()
                } label: {
                    Label("Add control", systemImage: "plus")
                }
                .buttonStyle(.tmnfSecondary)

                Spacer(minLength: 4)

                Button("Reset layout") {
                    model.resetLayout()
                }
                .buttonStyle(.tmnfSecondary)
            }
        }
        .padding(12)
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
