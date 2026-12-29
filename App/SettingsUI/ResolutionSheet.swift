import SwiftUI

/// Sheet for selecting the game's render resolution: the device's native
/// landscape size or a common fixed resolution. Changing it restarts the game
/// so Direct3D and the game config pick up the new display mode.
struct ResolutionSheet: View {
    @ObservedObject var model: ResolutionSettingsModel
    var onResolutionChange: (() -> Void)?

    var body: some View {
        TMNFSheetScaffold(title: "Resolution") {
            VStack(alignment: .leading, spacing: 10) {
                TMNFSectionHeader(title: "Game resolution")

                VStack(spacing: 0) {
                    ForEach(model.options) { option in
                        Button {
                            if model.select(option) {
                                onResolutionChange?()
                            }
                        } label: {
                            HStack(spacing: 10) {
                                Text(model.label(for: option))
                                    .font(.subheadline)
                                    .foregroundStyle(TMNFTheme.textPrimary)
                                Spacer()
                                if model.selected == option {
                                    Image(systemName: "checkmark.circle.fill")
                                        .foregroundStyle(TMNFTheme.accent)
                                }
                            }
                            .frame(minHeight: TMNFTheme.minTap)
                            .contentShape(Rectangle())
                        }
                        .buttonStyle(.plain)
                        .accessibilityIdentifier("resolution.option.\(option.rawValue)")

                        if option != model.options.last {
                            Divider().overlay(TMNFTheme.stroke)
                        }
                    }
                }
                .tmnfCard(padding: 12)

                Text("Native uses the screen's full landscape resolution. Fixed sizes are scaled to fit the screen without changing the game's aspect. Changing resolution restarts the game.")
                    .font(.footnote)
                    .foregroundStyle(TMNFTheme.textTertiary)
            }

            VStack(alignment: .leading, spacing: 8) {
                TMNFSectionHeader(title: "Active")
                TMNFInfoRow(title: "Selected", value: model.activeSummary)
                    .accessibilityIdentifier("resolution.active")
                TMNFInfoRow(title: "Native", value: "\(model.nativeSize.width) × \(model.nativeSize.height)")
                    .accessibilityIdentifier("resolution.native")
            }
            .tmnfCard()
        }
        .onAppear {
            model.reload()
        }
    }
}
