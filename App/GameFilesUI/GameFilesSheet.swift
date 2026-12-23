import SwiftUI
import UniformTypeIdentifiers

/// Sheet showing whether the TrackMania Nations Forever game files are
/// installed in app-private storage, and letting the user pick
/// `tmnationsforever_setup.exe` (or another game file) to import.
struct GameFilesSheet: View {
    @ObservedObject var model: GameFilesModel
    @Environment(\.dismiss) private var dismiss
    @State private var showFileImporter = false

    var body: some View {
        NavigationStack {
            Form {
                Section("Installed status") {
                    HStack(spacing: 8) {
                        Circle()
                            .fill(model.status.executableFound ? Color.green : Color.orange)
                            .frame(width: 9, height: 9)

                        Text(model.status.statusLine)
                            .font(.subheadline.weight(.medium))
                            .accessibilityIdentifier("files.statusLine")
                    }

                    Text(model.status.sizeLine)
                        .font(.caption.monospaced())
                        .foregroundStyle(.secondary)
                        .accessibilityIdentifier("files.sizeLine")

                    if model.isRefreshing {
                        HStack(spacing: 8) {
                            ProgressView()
                            Text("Scanning Game folder…")
                                .font(.caption)
                                .foregroundStyle(.secondary)
                        }
                    }
                }

                Section {
                    Button {
                        showFileImporter = true
                    } label: {
                        Label("Choose setup installer (tmnationsforever_setup.exe)", systemImage: "folder.badge.plus")
                    }
                    .disabled(model.isUnpacking)
                    .accessibilityIdentifier("files.chooseButton")

                    Button {
                        model.refreshStatusInBackground()
                    } label: {
                        Label("Refresh status", systemImage: "arrow.clockwise")
                    }
                    .disabled(model.isUnpacking || model.isRefreshing)
                    .accessibilityIdentifier("files.refreshButton")
                } header: {
                    Text("Import")
                } footer: {
                    Text("App-private storage only. No Files-app folder exposure. Selecting tmnationsforever_setup.exe unpacks it into the private Game folder; other files are copied directly.")
                }

                if model.isUnpacking {
                    Section("Unpacking") {
                        if model.progressTotal > 0 {
                            ProgressView(value: model.unpackProgress)
                        } else {
                            ProgressView()
                        }

                        Text(model.unpackText)
                            .font(.caption.monospaced())
                            .accessibilityIdentifier("files.progressText")
                    }
                } else if !model.lastResultMessage.isEmpty {
                    Section("Last import") {
                        Text(model.lastResultMessage)
                            .font(.footnote.monospaced())
                            .foregroundStyle(model.lastResultFailed ? Color.red : Color.primary)
                            .accessibilityIdentifier("files.lastResult")
                    }
                }
            }
            .navigationTitle("Game files")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .confirmationAction) {
                    Button("Done") {
                        dismiss()
                    }
                }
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
