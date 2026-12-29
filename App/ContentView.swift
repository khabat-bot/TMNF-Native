import SwiftUI
import UIKit
import UniformTypeIdentifiers

struct ContentView: View {
    @State private var startup = StartupResult.failedRead()
    @State private var renderTest = RenderTestResult.failedRead()
    @State private var logLines: [String] = []
    @State private var didRun = false
    @State private var showImportChoice = false
    @State private var showFileImporter = false
    @State private var showFolderImporter = false
    @State private var unpacking = false
    @State private var unpackProgress = 0.0
    @State private var unpackText = ""

    private var version: String {
        let short = Bundle.main.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String ?? "?"
        let build = Bundle.main.object(forInfoDictionaryKey: "CFBundleVersion") as? String ?? "?"
        return "Version \(short) (\(build))"
    }

    var body: some View {
        ZStack {
            TMNFBackdrop()

            ScrollView {
                VStack(alignment: .leading, spacing: TMNFTheme.spacing) {
                    hero
                    statusCard
                    actionsCard
                    logCard
                    footer
                }
                .padding(TMNFTheme.pagePadding)
                .padding(.bottom, 24)
            }

            if unpacking {
                unpackBanner
            }
        }
        .preferredColorScheme(.dark)
        .task {
            runStartupIfNeeded()
        }
        .confirmationDialog("Import game files", isPresented: $showImportChoice, titleVisibility: .visible) {
            Button("Choose a file (TmForever.exe, etc.)") { showFileImporter = true }
            Button("Choose a game folder") { showFolderImporter = true }
            Button("Cancel", role: .cancel) {}
        }
        .fileImporter(
            isPresented: $showFileImporter,
            allowedContentTypes: [.item],
            allowsMultipleSelection: false
        ) { result in
            switch result {
            case .success(let urls):
                if let url = urls.first {
                    Task { @MainActor in await handleImport(url) }
                }
            case .failure(let error):
                appendLog("[import] FAILED: \(error.localizedDescription)")
            }
        }
        .fileImporter(
            isPresented: $showFolderImporter,
            allowedContentTypes: [.folder],
            allowsMultipleSelection: false
        ) { result in
            switch result {
            case .success(let urls):
                if let url = urls.first {
                    Task { @MainActor in await handleImport(url) }
                }
            case .failure(let error):
                appendLog("[import] FAILED: \(error.localizedDescription)")
            }
        }
    }

    // MARK: - Redesigned sections

    private var hero: some View {
        VStack(alignment: .leading, spacing: 8) {
            HStack(spacing: 12) {
                Image(systemName: "flag.checkered")
                    .font(.title2.weight(.bold))
                    .foregroundStyle(TMNFTheme.accent)
                    .frame(width: 48, height: 48)
                    .background(
                        RoundedRectangle(cornerRadius: 14, style: .continuous)
                            .fill(TMNFTheme.surface)
                    )

                VStack(alignment: .leading, spacing: 2) {
                    Text("TMNF-Native")
                        .font(.largeTitle.bold())
                        .foregroundStyle(TMNFTheme.textPrimary)
                    Text("TrackMania Nations Forever on iPhone")
                        .font(.subheadline)
                        .foregroundStyle(TMNFTheme.textSecondary)
                }
            }

            HStack(spacing: 8) {
                TMNFStatusChip(version, systemImage: "info.circle")
                TMNFStatusChip("D3D9 to Metal", systemImage: "square.stack.3d.up")
            }
            .padding(.top, 2)
        }
    }

    private var statusCard: some View {
        VStack(alignment: .leading, spacing: 10) {
            TMNFSectionHeader(title: "Diagnostics")

            HStack(spacing: 8) {
                Image(systemName: startup.passed ? "checkmark.circle.fill" : "xmark.circle.fill")
                    .foregroundStyle(startup.passed ? TMNFTheme.success : TMNFTheme.danger)
                Text(startup.passed ? "Startup passed" : "Startup failed")
                    .font(.headline)
                    .foregroundStyle(TMNFTheme.textPrimary)
                Spacer(minLength: 8)
                Image(systemName: renderTest.passed ? "checkmark.circle.fill" : "xmark.circle.fill")
                    .foregroundStyle(renderTest.passed ? TMNFTheme.success : TMNFTheme.danger)
                Text("Metal")
                    .font(.subheadline)
                    .foregroundStyle(TMNFTheme.textSecondary)
            }

            Text(startup.summaryLine)
                .font(.caption.monospaced())
                .foregroundStyle(TMNFTheme.textSecondary)
                .fixedSize(horizontal: false, vertical: true)

            Text(startup.detailLine)
                .font(.caption2.monospaced())
                .foregroundStyle(TMNFTheme.textTertiary)
                .fixedSize(horizontal: false, vertical: true)
        }
        .tmnfCard()
    }

    private var actionsCard: some View {
        VStack(alignment: .leading, spacing: 10) {
            TMNFSectionHeader(title: "Get started")

            Button {
                showImportChoice = true
            } label: {
                Label("Import game files", systemImage: "folder.badge.plus")
                    .font(.headline)
            }
            .buttonStyle(.tmnfPrimaryFull)
            .disabled(unpacking)

            HStack(spacing: 8) {
                Button {
                    exportLog()
                } label: {
                    Label("Export log", systemImage: "square.and.arrow.up")
                        .frame(maxWidth: .infinity)
                }
                .buttonStyle(.tmnfSecondary)

                Button {
                    copyLog()
                } label: {
                    Label("Copy log", systemImage: "doc.on.doc")
                        .frame(maxWidth: .infinity)
                }
                .buttonStyle(.tmnfSecondary)
            }

            Text("Pick \"tmnationsforever_setup.exe\" or a game folder. Game files go to Documents/TMNFNative/Game, visible in Files.")
                .font(.footnote)
                .foregroundStyle(TMNFTheme.textTertiary)
        }
        .tmnfCard()
    }

    private var logCard: some View {
        InAppLogPanel(
            lines: logLines,
            onCopy: { copyLog() },
            onExport: { exportLog() }
        )
        .frame(height: 280)
    }

    private var footer: some View {
        VStack(alignment: .leading, spacing: 3) {
            Text("Emulator core by rstreefland (tmnf-wasm)")
            Text("Game folder is in Documents, visible in Files under On My iPhone > TMNF-Native.")
        }
        .font(.footnote)
        .foregroundStyle(TMNFTheme.textTertiary)
        .padding(.top, 4)
    }

    private var unpackBanner: some View {
        VStack(spacing: 8) {
            ProgressView(value: unpackProgress)
                .tint(TMNFTheme.accent)
            Text(unpackText)
                .font(.caption.monospaced())
                .foregroundStyle(TMNFTheme.textPrimary)
                .lineLimit(2)
        }
        .padding(14)
        .frame(maxWidth: 420)
        .background(
            RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                .fill(TMNFTheme.surfaceStrong)
        )
        .overlay(
            RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                .stroke(TMNFTheme.stroke, lineWidth: 1)
        )
        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .bottom)
        .padding(.bottom, 16)
        .padding(.horizontal, 16)
    }

    // MARK: - Actions

    private func runStartupIfNeeded() {
        guard !didRun else { return }
        didRun = true
        PersistentLogFile.reset()
        let result = StartupRunner.runAtLaunch()
        startup = result
        var lines = ["[launch] \(version)"]
        lines.append(contentsOf: result.logLines.map { "[startup] \($0)" })
        let render = MetalRenderer.runSelfTest()
        renderTest = render
        lines.append(contentsOf: render.logLines.map { "[metal] \($0)" })
        logLines = lines
        for line in lines { PersistentLogFile.append(line) }
    }

    @MainActor
    private func handleImport(_ source: URL) async {
        guard !unpacking else {
            appendLog("[import] busy: already unpacking")
            return
        }
        let didAccess = source.startAccessingSecurityScopedResource()
        defer { if didAccess { source.stopAccessingSecurityScopedResource() } }

        let isDir = (try? source.resourceValues(forKeys: [.isDirectoryKey]).isDirectory) ?? false
        let lowerName = source.lastPathComponent.lowercased()
        let likelySetup = lowerName.contains("tmnationsforever_setup") ||
                          lowerName.contains("inno") ||
                          lowerName.hasSuffix("setup.exe")
        if !isDir {
            let desc = InnoExtractor.describe(source)
            appendLog("[import] detect \(source.lastPathComponent): \(desc)")
            let detected = InnoExtractor.isInstaller(source)
            appendLog("[import] detection: isInstaller=\(detected) likelySetup=\(likelySetup)")
            if detected || likelySetup {
                await unpackInstaller(source)
                return
            }
        }
        do {
            let item = try GameFileStore.importItem(from: source)
            let kind = item.isDirectory ? "folder" : "file"
            appendLog("[import] \(kind) \(item.name) (\(item.bytes) bytes) -> \(item.destination)")
            runStartupAfterImport()
        } catch {
            appendLog("[import] FAILED: \(error.localizedDescription)")
        }
    }

    @MainActor
    private func unpackInstaller(_ source: URL) async {
        unpacking = true
        unpackProgress = 0.0
        unpackText = "Reading installer..."
        appendLog("[import] unpacking Inno Setup installer \(source.lastPathComponent) (large file, please wait)...")

        let gameRoot = GameFileStore.gameDirectory
        let oldCopy = gameRoot.appendingPathComponent(source.lastPathComponent)
        if oldCopy.standardizedFileURL != source.standardizedFileURL,
           FileManager.default.fileExists(atPath: oldCopy.path) {
            try? FileManager.default.removeItem(at: oldCopy)
            appendLog("[import] removed old copied installer from Game")
        }

        let poller = Task {
            while !Task.isCancelled {
                let p = InnoExtractor.progress()
                await MainActor.run {
                    if p.total > 0 {
                        unpackProgress = Double(p.done) / Double(p.total)
                        unpackText = "Unpacking \(p.done)/\(p.total) files, \(p.bytes / 1_000_000) MB"
                    } else {
                        unpackText = "Reading installer..."
                    }
                }
                if p.total > 0 && p.done >= p.total { break }
                try? await Task.sleep(nanoseconds: 250_000_000)
            }
        }

        let result = await Task.detached(priority: .userInitiated) {
            InnoExtractor.extract(setupURL: source, to: gameRoot)
        }.value

        poller.cancel()
        unpacking = false
        if result.ok {
            appendLog("[import] unpack PASS: files=\(result.files) bytes=\(result.bytes)")
        } else {
            let reason = result.logLines.last ?? "unknown error"
            appendLog("[import] unpack FAILED: \(reason)")
        }
        for line in result.logLines {
            appendLog("[inno] \(line)")
        }
        runStartupAfterImport()
    }

    @MainActor
    private func runStartupAfterImport() {
        if let exe = GameFileStore.launchExecutable() {
            let root = GameFileStore.gameDirectory
            GameDisplayMode.prepare(gameRoot: root)
            appendLog("[import] found \(exe.lastPathComponent) at Game/\(GameFileStore.relativePath(for: exe))")
            let result = StartupRunner.runImported(exeURL: exe, gameRoot: root)
            appendStartup(result)
        } else {
            appendLog("[import] TmForever.exe not found; running synthetic import PE instead")
            let result = StartupRunner.runSynthetic()
            appendStartup(result)
        }
    }

    private func appendStartup(_ result: StartupResult) {
        startup = result
        logLines.append(contentsOf: result.logLines.map { "[startup] \($0)" })
    }

    private func appendLog(_ line: String) {
        logLines.append(line)
        PersistentLogFile.append(line)
    }

    private func exportLog() {
        guard let url = LogFileExporter.write(logLines) else {
            appendLog("[export] FAILED: could not write log file")
            return
        }
        LogSharePresenter.present(fileURL: url)
    }

    private func copyLog() {
        let text = logLines.joined(separator: "\n") + "\n"
        UIPasteboard.general.string = text
        appendLog("[export] Log copied to clipboard.")
    }
}
