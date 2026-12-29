import SwiftUI
import UniformTypeIdentifiers

/// Sheet showing whether the TrackMania Nations Forever game files are
/// installed in the Documents Game folder, and letting the user pick
/// `tmnationsforever_setup.exe` (or another game file) to import.
struct GameFilesSheet: View {
    @ObservedObject var model: GameFilesModel
    @State private var showFileImporter = false

    var body: some View {
        TMNFSheetScaffold(title: "Game files") {
            VStack(alignment: .leading, spacing: 10) {
                TMNFSectionHeader(title: "Installed status")

                HStack(spacing: 8) {
                    Image(systemName: model.status.executableFound ? "checkmark.circle.fill" : "exclamationmark.circle.fill")
                        .foregroundStyle(model.status.executableFound ? TMNFTheme.success : TMNFTheme.warning)
                    Text(model.status.statusLine)
                        .font(.subheadline.weight(.medium))
                        .foregroundStyle(TMNFTheme.textPrimary)
                        .accessibilityIdentifier("files.statusLine")
                    Spacer(minLength: 0)
                }

                Text(model.status.sizeLine)
                    .font(.caption.monospaced())
                    .foregroundStyle(TMNFTheme.textSecondary)
                    .accessibilityIdentifier("files.sizeLine")

                if model.isRefreshing {
                    HStack(spacing: 8) {
                        ProgressView()
                            .tint(TMNFTheme.accent)
                        Text("Scanning Game folder…")
                            .font(.caption)
                            .foregroundStyle(TMNFTheme.textSecondary)
                    }
                }
            }
            .tmnfCard()

            VStack(alignment: .leading, spacing: 10) {
                TMNFSectionHeader(title: "Import")

                Button {
                    showFileImporter = true
                } label: {
                    Label("Choose setup installer", systemImage: "folder.badge.plus")
                }
                .buttonStyle(.tmnfPrimaryFull)
                .disabled(model.isUnpacking)
                .accessibilityIdentifier("files.chooseButton")

                Button {
                    model.refreshStatusInBackground()
                } label: {
                    Label("Refresh status", systemImage: "arrow.clockwise")
                }
                .buttonStyle(.tmnfSecondaryFull)
                .disabled(model.isUnpacking || model.isRefreshing)
                .accessibilityIdentifier("files.refreshButton")

                Text("Pick tmnationsforever_setup.exe to unpack it into the Documents Game folder, or any other game file to copy it. The Game folder is also visible in Files under On My iPhone > TMNF-Native.")
                    .font(.footnote)
                    .foregroundStyle(TMNFTheme.textTertiary)
            }
            .tmnfCard()

            if model.isUnpacking {
                VStack(alignment: .leading, spacing: 8) {
                    TMNFSectionHeader(title: "Unpacking")
                    if model.progressTotal > 0 {
                        ProgressView(value: model.unpackProgress)
                            .tint(TMNFTheme.accent)
                    } else {
                        ProgressView()
                            .tint(TMNFTheme.accent)
                    }
                    Text(model.unpackText)
                        .font(.caption.monospaced())
                        .foregroundStyle(TMNFTheme.textSecondary)
                        .accessibilityIdentifier("files.progressText")
                }
                .tmnfCard()
            } else if !model.lastResultMessage.isEmpty {
                VStack(alignment: .leading, spacing: 8) {
                    TMNFSectionHeader(title: "Last import")
                    Text(model.lastResultMessage)
                        .font(.footnote.monospaced())
                        .foregroundStyle(model.lastResultFailed ? TMNFTheme.danger : TMNFTheme.textSecondary)
                        .accessibilityIdentifier("files.lastResult")
                }
                .tmnfCard()
            }
        }
        .fileImporter(
            isPresented: $showFileImporter,
            allowedContentTypes: [.item],
            allowsMultipleSelection: false
        ) { result in
            switch result {
            case .success(let urls):
                if let url = urls.first {
                    Task { @MainActor in
                        await model.handleImport(url)
                    }
                }
            case .failure(let error):
                model.reportImportFailure(error)
            }
        }
        .onAppear {
            model.refreshStatusInBackground()
        }
    }
}
