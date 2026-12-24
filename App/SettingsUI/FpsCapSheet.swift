import SwiftUI

/// Sheet for the frame rate cap, the performance overlay switch and the app
/// version. Uses the shared card layout from `TMNFTheme`.
struct FpsCapSheet: View {
    @ObservedObject var model: FpsCapSettingsModel
    @StateObject private var perfModel = PerfOverlaySettingsModel()

    var body: some View {
        TMNFSheetScaffold(title: "Frame rate") {
            VStack(alignment: .leading, spacing: 10) {
                TMNFSectionHeader(title: "Frame rate cap")

                VStack(spacing: 0) {
                    ForEach(FpsCap.allCases) { option in
                        Button {
                            model.select(option)
                        } label: {
                            HStack(spacing: 10) {
                                Text(option.label)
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
                        .accessibilityIdentifier("fps.option.\(option.rawValue)")

                        if option != FpsCap.allCases.last {
                            Divider().overlay(TMNFTheme.stroke)
                        }
                    }
                }
                .tmnfCard(padding: 12)

                Text("Default is 60 FPS. Saved in app-private settings for the game layer.")
                    .font(.footnote)
                    .foregroundStyle(TMNFTheme.textTertiary)
            }

            VStack(alignment: .leading, spacing: 8) {
                TMNFSectionHeader(title: "Active")
                TMNFInfoRow(title: "Active cap", value: model.activeCapText)
                    .accessibilityIdentifier("fps.activeCap")
                TMNFInfoRow(title: "Display max", value: "\(model.displayMaxFramesPerSecond) Hz")
                    .accessibilityIdentifier("fps.displayMax")
                Text("Low Power Mode caps the display at 60 Hz.")
                    .font(.footnote)
                    .foregroundStyle(TMNFTheme.textTertiary)
                    .accessibilityIdentifier("fps.activeNote")
            }
            .tmnfCard()

            VStack(alignment: .leading, spacing: 8) {
                TMNFSectionHeader(title: "Overlay")
                Toggle(
                    "Show performance overlay",
                    isOn: Binding(
                        get: { perfModel.isEnabled },
                        set: { perfModel.setEnabled($0) }
                    )
                )
                .tint(TMNFTheme.accent)
                .frame(minHeight: TMNFTheme.minTap)
                .accessibilityIdentifier("perf.overlay.toggle")
                Text("Shows FPS, the active cap, late frames and the drawable size at the top left of the game screen.")
                    .font(.footnote)
                    .foregroundStyle(TMNFTheme.textTertiary)
            }
            .tmnfCard()

            VStack(alignment: .leading, spacing: 8) {
                TMNFSectionHeader(title: "App")
                TMNFInfoRow(title: "Version", value: model.versionLine)
                    .accessibilityIdentifier("fps.version")
            }
            .tmnfCard()
        }
        .onAppear {
            model.reload()
            perfModel.reload()
        }
    }
}
