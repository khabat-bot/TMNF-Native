import SwiftUI
import UniformTypeIdentifiers

/// Menu sheet for choosing which executable Start runs. Lists the .exe files
/// already in the Game folder and lets the user pick one from Files too.
struct StartupExeSheet: View {
    @ObservedObject var model: StartupExeModel
    @State private var showFileImporter = false

    var body: some View {
        TMNFSheetScaffold(title: "Startup executable") {
            VStack(alignment: .leading, spacing: 10) {
                TMNFSectionHeader(title: "Start runs")
                HStack(spacing: 8) {
                    Image(systemName: "play.rectangle.fill")
                        .foregroundStyle(TMNFTheme.accent)
                    Text(model.selectedDisplayText)
                        .font(.subheadline.weight(.medium))
                        .foregroundStyle(TMNFTheme.textPrimary)
                        .lineLimit(2)
                        .accessibilityIdentifier("startupExe.current")
                    Spacer(minLength: 0)
                }
                Text("Choose an executable before tapping Start. The game itself is TmForever.exe; TmForeverLauncher.exe starts the TrackMania launcher.")
                    .font(.footnote)
                    .foregroundStyle(TMNFTheme.textTertiary)
            }
            .tmnfCard()

            VStack(alignment: .leading, spacing: 8) {
                TMNFSectionHeader(title: "Executables in Game folder")
                Button {
                    model.selectDefault()
                } label: {
                    HStack(spacing: 10) {
                        Image(systemName: "gearshape")
                            .frame(width: 22)
                        Text("Default (TmForever.exe)")
                            .foregroundStyle(TMNFTheme.textPrimary)
                        Spacer(minLength: 8)
                        if model.isAutomatic {
                            Image(systemName: "checkmark.circle.fill")
                                .foregroundStyle(TMNFTheme.accent)
                        }
                    }
                    .frame(minHeight: TMNFTheme.minTap)
                }
                .buttonStyle(.plain)
                .accessibilityIdentifier("startupExe.default")

                if model.executables.isEmpty {
                    Text("No .exe files found in the Game folder yet. Import the game files or choose an .exe from Files below.")
                        .font(.footnote)
                        .foregroundStyle(TMNFTheme.textTertiary)
                } else {
                    ForEach(model.executables, id: \.self) { url in
                        Button {
                            model.select(url)
                        } label: {
                            HStack(spacing: 10) {
                                Image(systemName: "terminal")
                                    .frame(width: 22)
                                Text(model.displayName(for: url))
                                    .foregroundStyle(TMNFTheme.textPrimary)
                                    .lineLimit(2)
                                    .multilineTextAlignment(.leading)
                                Spacer(minLength: 8)
                                if model.isSelected(url) {
                                    Image(systemName: "checkmark.circle.fill")
                                        .foregroundStyle(TMNFTheme.accent)
                                }
                            }
                            .frame(minHeight: TMNFTheme.minTap)
                        }
                        .buttonStyle(.plain)
                        .accessibilityIdentifier("startupExe.\(url.lastPathComponent)")
                    }
                }
            }
            .tmnfCard()

            VStack(alignment: .leading, spacing: 10) {
                TMNFSectionHeader(title: "Choose from Files")
                Button {
                    showFileImporter = true
                } label: {
                    Label("Choose .exe file…", systemImage: "folder.badge.plus")
                }
                .buttonStyle(.tmnfPrimaryFull)
                .accessibilityIdentifier("startupExe.chooseButton")
                Text("Pick TmForever.exe, TmForeverLauncher.exe or another Windows .exe. It is copied to the Game folder and selected for Start.")
                    .font(.footnote)
                    .foregroundStyle(TMNFTheme.textTertiary)
                if !model.message.isEmpty {
                    Text(model.message)
                        .font(.footnote)
                        .foregroundStyle(model.lastOperationFailed ? TMNFTheme.danger : TMNFTheme.textSecondary)
                        .accessibilityIdentifier("startupExe.message")
                }
            }
            .tmnfCard()
        }
        .fileImporter(
            isPresented: $showFileImporter,
            allowedContentTypes: [.item],
            allowsMultipleSelection: false
        ) { result in
            switch result {
            case .success(let urls):
                if let url = urls.first {
                    Task { @MainActor in await model.handleFileChoice(url) }
                }
            case .failure(let error):
                model.reportChoiceFailure(error)
            }
        }
        .onAppear {
            model.refresh()
        }
    }
}
