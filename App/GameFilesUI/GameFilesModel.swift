import Foundation

/// View model for the Game files sheet on the game screen.
///
/// Mirrors the import flow in `ContentView`: detects Inno Setup installers via
/// `InnoExtractor.describe` / `isInstaller`, extracts off the main thread while
/// polling progress every 0.25 s, and forwards `[import]` / `[inno]` lines to
/// the game screen log panel via `GameScreenBridge`. Never calls
/// `StartupRunner` or starts the game.
@MainActor
final class GameFilesModel: ObservableObject {
    @Published private(set) var status: GameFilesStatus = .empty
    @Published private(set) var isRefreshing = false
    @Published private(set) var isUnpacking = false
    @Published private(set) var unpackProgress = 0.0
    @Published private(set) var unpackText = ""
    @Published private(set) var progressDone = 0
    @Published private(set) var progressTotal = 0
    @Published private(set) var progressBytes: UInt64 = 0
    @Published private(set) var lastResultMessage = ""
    @Published private(set) var lastResultFailed = false

    private let inspector: GameFilesInspector
    private let importer: GameFileImporter
    private let extractor: GameInstallerExtractor
    private let logger: GameFilesLogger
    private let pollIntervalNanoseconds: UInt64
    private var scanTask: Task<Void, Never>?
    private var scanGeneration = 0
    private var unpackRun = 0
    private var isImporting = false

    init(
        inspector: GameFilesInspector = LiveGameFilesInspector(),
        importer: GameFileImporter = LiveGameFileImporter(),
        extractor: GameInstallerExtractor = LiveGameInstallerExtractor(),
        logger: GameFilesLogger? = nil,
        pollIntervalNanoseconds: UInt64 = 250_000_000
    ) {
        self.inspector = inspector
        self.importer = importer
        self.extractor = extractor
        self.logger = logger ?? LiveGameFilesLogger()
        self.pollIntervalNanoseconds = pollIntervalNanoseconds
    }

    // MARK: Status

    func refreshStatus() {
        status = inspector.scan()
    }

    func refreshStatusInBackground() {
        scanTask?.cancel()
        scanGeneration += 1
        let generation = scanGeneration
        isRefreshing = true
        let inspector = self.inspector
        scanTask = Task { @MainActor [weak self] in
            let scanned = await Task.detached(priority: .utility) {
                inspector.scan()
            }.value
            guard let self, !Task.isCancelled, generation == self.scanGeneration else { return }
            self.status = scanned
            self.isRefreshing = false
        }
    }

    /// Scans the Game folder off the main actor so a large installed tree does
    /// not stall the game screen.
    private func scanStatus() async -> GameFilesStatus {
        let inspector = self.inspector
        return await Task.detached(priority: .utility) {
            inspector.scan()
        }.value
    }

    // MARK: Import

    func reportImportFailure(_ error: Error) {
        let message = "[import] FAILED: \(error.localizedDescription)"
        lastResultMessage = "Import failed: \(error.localizedDescription)"
        lastResultFailed = true
        logger.append(message)
    }

    func handleImport(_ source: URL) async {
        guard !isUnpacking, !isImporting else {
            logger.append("[import] busy: already unpacking")
            return
        }
        isImporting = true
        defer { isImporting = false }

        let didAccess = source.startAccessingSecurityScopedResource()
        defer { if didAccess { source.stopAccessingSecurityScopedResource() } }

        let isDir = (try? source.resourceValues(forKeys: [.isDirectoryKey]).isDirectory) ?? false
        let lowerName = source.lastPathComponent.lowercased()
        let likelySetup = lowerName.contains("tmnationsforever_setup") ||
            lowerName.contains("inno") ||
            lowerName.hasSuffix("setup.exe")

        if !isDir {
            let extractor = self.extractor
            let (desc, detected) = await Task.detached(priority: .utility) {
                (extractor.describe(source), extractor.isInstaller(source))
            }.value
            logger.append("[import] detect \(source.lastPathComponent): \(desc)")
            logger.append("[import] detection: isInstaller=\(detected) likelySetup=\(likelySetup)")
            if detected || likelySetup {
                await unpackInstaller(source)
                return
            }
        }

        do {
            let importer = self.importer
            let item = try await Task.detached(priority: .userInitiated) {
                try importer.importItem(from: source)
            }.value
            let kind = item.isDirectory ? "folder" : "file"
            logger.append("[import] \(kind) \(item.name) (\(item.bytes) bytes) -> \(item.destination)")
            lastResultMessage = "Imported \(item.name) to \(item.destination)"
            lastResultFailed = false
            status = await scanStatus()
            logExecutableStatus()
        } catch {
            reportImportFailure(error)
        }
    }

    // MARK: Unpack

    private func unpackInstaller(_ source: URL) async {
        unpackRun += 1
        let run = unpackRun
        isUnpacking = true
        unpackProgress = 0.0
        progressDone = 0
        progressTotal = 0
        progressBytes = 0
        unpackText = "Reading installer..."
        lastResultMessage = ""
        lastResultFailed = false

        logger.openLogPanel()
        logger.append("[import] unpacking Inno Setup installer \(source.lastPathComponent) (large file, please wait)...")

        let gameRoot = inspector.gameDirectory
        let oldCopy = gameRoot.appendingPathComponent(source.lastPathComponent)
        if oldCopy.standardizedFileURL != source.standardizedFileURL,
           FileManager.default.fileExists(atPath: oldCopy.path) {
            try? FileManager.default.removeItem(at: oldCopy)
            logger.append("[import] removed old copied installer from Game")
        }

        let extractor = self.extractor
        let interval = self.pollIntervalNanoseconds
        let poller = Task { @MainActor [weak self] in
            while !Task.isCancelled {
                let p = extractor.progress()
                self?.applyProgress(p, run: run)
                if p.total > 0 && p.done >= p.total { break }
                try? await Task.sleep(nanoseconds: interval)
            }
        }

        let result = await Task.detached(priority: .userInitiated) {
            extractor.extract(setupURL: source, to: gameRoot)
        }.value

        poller.cancel()
        isUnpacking = false
        unpackRun += 1

        if result.ok {
            unpackProgress = 1.0
            unpackText = "Unpacked \(result.files) files, \(result.bytes / 1_000_000) MB"
            lastResultMessage = "Unpack PASS: \(result.files) files, \(result.bytes / 1_000_000) MB"
            lastResultFailed = false
            logger.append("[import] unpack PASS: files=\(result.files) bytes=\(result.bytes)")
        } else {
            let reason = result.logLines.last ?? "unknown error"
            unpackText = "Unpack failed: \(reason)"
            lastResultMessage = "Unpack FAILED: \(reason)"
            lastResultFailed = true
            logger.append("[import] unpack FAILED: \(reason)")
        }

        for line in result.logLines {
            logger.append("[inno] \(line)")
        }

        status = await scanStatus()
        logExecutableStatus()
    }

    private func applyProgress(_ p: InnoProgressInfo, run: Int) {
        guard isUnpacking, run == unpackRun else { return }
        progressDone = Int(p.done)
        progressTotal = Int(p.total)
        progressBytes = p.bytes
        if p.total > 0 {
            unpackProgress = min(1.0, Double(p.done) / Double(p.total))
            unpackText = "Unpacking \(p.done)/\(p.total) files, \(p.bytes / 1_000_000) MB"
        } else {
            unpackProgress = 0.0
            unpackText = "Reading installer..."
        }
    }

    private func logExecutableStatus() {
        if status.executableFound, let path = status.executableRelativePath {
            logger.append("[import] found TmForever.exe at \(path)")
        } else {
            logger.append("[import] TmForever.exe not found in Game folder")
        }
    }
}
