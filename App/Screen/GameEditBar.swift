import SwiftUI

/// Compact bottom editor panel for the selected control. It never scrolls and
/// sits in a small floating card (width <= 300 pt) that the user can drag by
/// its top grip. The play screen is never shifted by this panel.
struct GameEditBar: View {
    @ObservedObject var model: InputOverlayModel
    let height: CGFloat
    let onAddKey: () -> Void
    let onChangeKey: () -> Void

    var body: some View {
        VStack(spacing: 6) {
            if let index = model.selectedSpecIndex() {
                let spec = model.specs[index]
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

                    compactIconButton("key", systemImage: "keyboard", label: "Change key", action: onChangeKey)
                    compactIconButton("trash", systemImage: "trash", label: "Delete control", action: { model.deleteSelected() })
                }

                slider(
                    title: "Size",
                    value: Binding(
                        get: { model.selectedSizePoints(height: height) },
                        set: { model.setSelectedSizePoints($0, height: height) }
                    ),
                    range: Double(TouchControlLimits.minSide)...Double(TouchControlLimits.maxSide),
                    valueText: "\(Int(model.selectedSizePoints(height: height).rounded()))"
                )

                slider(
                    title: "Fade",
                    value: Binding(
                        get: { model.selectedOpacity() },
                        set: { model.setSelectedOpacity($0) }
                    ),
                    range: Double(TouchControlLimits.minOpacity)...Double(TouchControlLimits.maxOpacity),
                    valueText: "\(Int((model.selectedOpacity() * 100).rounded()))%"
                )
            } else {
                Text("Tap a control to select it. Drag it to move.")
                    .font(.caption)
                    .foregroundStyle(TMNFTheme.textSecondary)
                    .frame(maxWidth: .infinity, alignment: .leading)
            }

            HStack(spacing: 6) {
                compactButton("Add", systemImage: "plus", action: onAddKey)
                Spacer(minLength: 2)
                compactButton("Reset", systemImage: "arrow.counterclockwise", action: { model.resetLayout() })
            }
        }
        .padding(8)
        .background(
            RoundedRectangle(cornerRadius: TMNFTheme.cardCorner, style: .continuous)
                .fill(TMNFTheme.surfaceStrong)
        )
        .overlay(
            RoundedRectangle(cornerRadius: TMNFTheme.cardCorner, style: .continuous)
                .stroke(TMNFTheme.stroke, lineWidth: 1)
        )
    }

    private func slider(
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

    private func compactIconButton(
        _ id: String,
        systemImage: String,
        label: String,
        action: @escaping () -> Void
    ) -> some View {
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

    private func compactButton(
        _ title: String,
        systemImage: String,
        action: @escaping () -> Void
    ) -> some View {
        Button(action: action) {
            Label(title, systemImage: systemImage)
                .font(.caption.weight(.semibold))
                .foregroundStyle(TMNFTheme.textPrimary)
                .padding(.horizontal, 8)
                .frame(minHeight: 32)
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
    }
}
