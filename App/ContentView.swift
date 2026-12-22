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
            LinearGradient(
                colors: [.black, Color(red: 0.08, green: 0.08, blue: 0.12)],
                startPoint: .top,
                endPoint: .bottom
            )
            .ignoresSafeArea()

            HStack(alignment: .top, spacing: 18) {
                VStack(alignment: .leading, spacing: 10) {
                    Text("TMNF-Native")
                        .font(.title.bold())
                        .foregroundStyle(.white)

                    Text("A native iOS port of TrackMania Nations Forever")
                        .font(.subheadline)
                        .foregroundStyle(.white.opacity(0.75))

                    Text(version)
                        .font(.callout.monospacedDigit())
                        .foregroundStyle(.white.opacity(0.9))

                    Text("Step 5: D3D9 to Metal")
                        .font(.footnote)
                        .foregroundStyle(.white.opacity(0.65))

                    Spacer(minLength: 6)

                    Button {
                        showImportChoice = true
                    } label: {
                        Label("Import game files", systemImage: "folder.badge.plus")
                            .frame(maxWidth: .infinity)
                    }
                    .buttonStyle(.bordered)
                    .disabled(unpacking)

                    HStack(spacing: 8) {
                        Button {
                            exportLog()
                        } label: {
                            Label("Export log", systemImage: "square.and.arrow.up")
                                .frame(maxWidth: .infinity)
                        }
                        .buttonStyle(.bordered)

                        Button {
                            copyLog()
                        } label: {
                            Label("Copy log", systemImage: "doc.on.doc")
                                .frame(maxWidth: .infinity)
                        }
                        .buttonStyle(.bordered)
                    }

                    Text("Emulator core by rstreefland (tmnf-wasm)")
                        .font(.footnote)
                        .foregroundStyle(.white.opacity(0.55))

                    Text("App-private storage. No Files-app folder exposure.")
                        .font(.footnote)
                        .foregroundStyle(.white.opacity(0.55))
                }
                .frame(width: 290, alignment: .leading)

                VStack(alignment: .leading, spacing: 8) {
                    HStack(spacing: 8) {
                        Circle()
                            .fill(startup.passed ? Color.green : Color.red)
                            .frame(width: 10, height: 10)

                        Text(startup.passed ? "Startup PASS" : "Startup FAIL")
                            .font(.headline)
                            .foregroundStyle(.white)
                    }

                    Text(startup.summaryLine)
                        .font(.caption.monospaced())
                        .foregroundStyle(.white.opacity(0.9))
                        .fixedSize(horizontal: false, vertical: true)

                    Text(startup.detailLine)
                        .font(.caption2.monospaced())
                        .foregroundStyle(.white.opacity(0.7))
                        .fixedSize(horizontal: false, vertical: true)

                    HStack(spacing: 6) {
                        Circle()
                            .fill(renderTest.passed ? Color.green : Color.red)
                            .frame(width: 7, height: 7)
                        Text("Metal triangle \(renderTest.passed ? "PASS" : "FAIL")")
                            .font(.caption2)
                            .foregroundStyle(.white.opacity(0.65))
                    }

                    InAppLogPanel(lines: logLines)
                        .frame(maxHeight: .infinity, alignment: .top)
                }
                .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topLeading)
            }
            .padding(20)

            if unpacking {
                VStack(spacing: 6) {
                    ProgressView(value: unpackProgress)
                        .tint(.white)
                    Text(unpackText)
                        .font(.caption2.monospaced())
                        .foregroundStyle(.white)
                        .lineLimit(2)
                }
                .padding(12)
                .frame(width: 380)
                .background(Color.black.opacity(0.88))
                .clipShape(RoundedRectangle(cornerRadius: 12, style: .continuous))
                .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .bottom)
                .padding(.bottom, 12)
            }
        }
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

    private func runStartupIfNeeded() {
        guard !didRun else { return }
        didRun = true
        let result = StartupRunner.runAtLaunch()
        startup = result
        var lines = ["[launch] \(version)"]
        lines.append(contentsOf: result.logLines.map { "[startup] \($0)" })
        let render = MetalRenderer.runSelfTest()
        renderTest = render
        lines.append(contentsOf: render.logLines.map { "[metal] \($0)" })
        logLines = lines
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
                          lowerName.contains("inno") || lowerName.hasSuffix("setup.exe")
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
        if let exe = GameFileStore.findExecutable() {
            appendLog("[import] found TmForever.exe at Game/\(GameFileStore.relativePath(for: exe))")
            let result = StartupRunner.runImported(exeURL: exe, gameRoot: GameFileStore.gameDirectory)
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
