import SwiftUI

/// Diagnostics sheet opened from the game screen menu: app version, current
/// status and the tail of the log. Keeps the play screen free of readouts
/// unless the user opens it.
struct GameDiagnosticsSheet: View {
    @ObservedObject var model: GameScreenModel
    @ObservedObject var chrome: GameChromeModel
    @ObservedObject var log: GameLogStore

    var body: some View {
        TMNFSheetScaffold(title: "Diagnostics") {
            VStack(alignment: .leading, spacing: 8) {
                TMNFSectionHeader(title: "App")
                TMNFInfoRow(title: "Version", value: model.versionLine)
                TMNFInfoRow(title: "Status", value: model.phase == .idle ? "Idle" : model.statusLine)
                TMNFInfoRow(title: "JIT", value: JitDiagnostics.currentStateText)
                    .accessibilityIdentifier("diagnostics.jit")
                Toggle("Use JIT (next start)", isOn: $model.jitEnabled)
                    .accessibilityIdentifier("diagnostics.jitToggle")
                TMNFInfoRow(title: "Top bar", value: chrome.topBarVisible ? "Shown" : "Hidden")
                TMNFInfoRow(title: "Controls", value: "\(model.inputModel.specs.count) buttons")
            }
            .tmnfCard()

            VStack(alignment: .leading, spacing: 8) {
                TMNFSectionHeader(title: "Recent log")
                let tail = Array(log.lines.suffix(40))
                if tail.isEmpty {
                    Text("No log lines yet.")
                        .font(.caption.monospaced())
                        .foregroundStyle(TMNFTheme.textTertiary)
                } else {
                    VStack(alignment: .leading, spacing: 3) {
                        ForEach(Array(tail.enumerated()), id: \.offset) { _, line in
                            Text(line)
                                .font(.caption2.monospaced())
                                .foregroundStyle(TMNFTheme.textSecondary)
                                .textSelection(.enabled)
                                .frame(maxWidth: .infinity, alignment: .leading)
                        }
                    }
                }
            }
            .tmnfCard()
        }
        .onAppear { log.publishNow() }
    }
}
