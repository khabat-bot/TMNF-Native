import XCTest
@testable import TMNFNative

// Game files sheet model tests. Uses fake inspector, importer, extractor, and
// logger so no real installer, disk extraction, or network is used.

private final class FakeGameFilesInspector: GameFilesInspector, @unchecked Sendable {
    private let lock = NSLock()
    private var storedStatus: GameFilesStatus
    let gameDirectory: URL

    init(
        gameDirectory: URL = URL(fileURLWithPath: "/tmp/tmnf-fake-game"),
        status: GameFilesStatus = .empty
    ) {
        self.gameDirectory = gameDirectory
        self.storedStatus = status
    }

    var currentStatus: GameFilesStatus {
        get {
            lock.lock()
            defer { lock.unlock() }
            return storedStatus
        }
        set {
            lock.lock()
            storedStatus = newValue
            lock.unlock()
        }
    }

    func scan() -> GameFilesStatus {
        currentStatus
    }
}

private final class FakeGameFileImporter: GameFileImporter, @unchecked Sendable {
    private let lock = NSLock()
    private var imported: [URL] = []
    var resultToReturn: Result<GameImportResult, Error> = .success(
        GameImportResult(name: "Nadeo.ini", bytes: 128, destination: "Game/Nadeo.ini", isDirectory: false)
    )

    var importedURLs: [URL] {
        lock.lock()
        defer { lock.unlock() }
        return imported
    }

    func importItem(from source: URL) throws -> GameImportResult {
        lock.lock()
        imported.append(source)
        let result = resultToReturn
        lock.unlock()
        return try result.get()
    }
}

private final class FakeGameInstallerExtractor: GameInstallerExtractor, @unchecked Sendable {
    private let lock = NSLock()
    private var descriptionText = "PE32 Inno Setup 5.1.14"
    private var installerFlag = true
    private var progressQueue: [InnoProgressInfo] = []
    private var lastProgress = InnoProgressInfo(done: 0, total: 0, bytes: 0, path: "")
    private var unpackResult = InnoUnpackResult(ok: true, files: 0, bytes: 0, logText: "")
    private var delaySeconds: TimeInterval = 0
    private var extractCallCount = 0

    func configure(
        describe: String = "PE32 Inno Setup 5.1.14",
        isInstaller: Bool = true,
        progressSteps: [InnoProgressInfo] = [],
        result: InnoUnpackResult,
        delaySeconds: TimeInterval = 0
    ) {
        lock.lock()
        descriptionText = describe
        installerFlag = isInstaller
        progressQueue = progressSteps
        lastProgress = progressSteps.first ?? InnoProgressInfo(done: 0, total: 0, bytes: 0, path: "")
        unpackResult = result
        self.delaySeconds = delaySeconds
        lock.unlock()
    }

    var extractCalls: Int {
        lock.lock()
        defer { lock.unlock() }
        return extractCallCount
    }

    func describe(_ url: URL) -> String {
        lock.lock()
        defer { lock.unlock() }
        return descriptionText
    }

    func isInstaller(_ url: URL) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        return installerFlag
    }

    func progress() -> InnoProgressInfo {
        lock.lock()
        defer { lock.unlock() }
        if !progressQueue.isEmpty {
            lastProgress = progressQueue.removeFirst()
        }
        return lastProgress
    }

    func extract(setupURL: URL, to gameRoot: URL) -> InnoUnpackResult {
        lock.lock()
        extractCallCount += 1
        let delay = delaySeconds
        let result = unpackResult
        lock.unlock()
        if delay > 0 {
            Thread.sleep(forTimeInterval: delay)
        }
        return result
    }
}

@MainActor
private final class FakeGameFilesLogger: GameFilesLogger {
    var lines: [String] = []
    var openLogPanelCount = 0

    func append(_ line: String) {
        lines.append(line)
    }

    func openLogPanel() {
        openLogPanelCount += 1
    }
}

private enum FakeImportError: LocalizedError {
    case unreadable

    var errorDescription: String? {
        "file could not be read"
    }
}

final class GameFilesUITests: XCTestCase {

    func testStatusFormattingInstalledAndNotInstalled() {
        let missing = GameFilesStatus.empty
        XCTAssertEqual(missing.statusLine, "Not installed · TmForever.exe not found")
        XCTAssertEqual(missing.sizeLine, "0 files · 0.0 MB")

        let installed = GameFilesStatus(
            executableFound: true,
            executableRelativePath: "Game/TmForever.exe",
            fileCount: 420,
            totalBytes: 512_300_000
        )
        XCTAssertEqual(installed.statusLine, "Installed · TmForever.exe at Game/TmForever.exe")
        XCTAssertEqual(installed.sizeLine, "420 files · 512.3 MB")
    }

    @MainActor
    func testRefreshStatusReadsInspector() {
        let inspector = FakeGameFilesInspector(
            status: GameFilesStatus(
                executableFound: true,
                executableRelativePath: "Game/TmForever.exe",
                fileCount: 12,
                totalBytes: 4_500_000
            )
        )
        let model = GameFilesModel(
            inspector: inspector,
            importer: FakeGameFileImporter(),
            extractor: FakeGameInstallerExtractor(),
            logger: FakeGameFilesLogger(),
            pollIntervalNanoseconds: 10_000_000
        )

        model.refreshStatus()

        XCTAssertTrue(model.status.executableFound)
        XCTAssertEqual(model.status.executableRelativePath, "Game/TmForever.exe")
        XCTAssertEqual(model.status.fileCount, 12)
        XCTAssertEqual(model.status.totalBytes, 4_500_000)
    }

    @MainActor
    func testUnpackPassOpensLogUpdatesProgressAndLogsLines() async {
        let inspector = FakeGameFilesInspector(status: .empty)
        let importer = FakeGameFileImporter()
        let extractor = FakeGameInstallerExtractor()
        let logger = FakeGameFilesLogger()

        extractor.configure(
            describe: "PE32 Inno Setup 5.1.14",
            isInstaller: true,
            progressSteps: [
                InnoProgressInfo(done: 5, total: 10, bytes: 12_000_000, path: "Game.pak"),
                InnoProgressInfo(done: 10, total: 10, bytes: 24_000_000, path: "TmForever.exe")
            ],
            result: InnoUnpackResult(
                ok: true,
                files: 10,
                bytes: 24_000_000,
                logText: "header ok\nextracted 10 files"
            ),
            delaySeconds: 0.05
        )

        let model = GameFilesModel(
            inspector: inspector,
            importer: importer,
            extractor: extractor,
            logger: logger,
            pollIntervalNanoseconds: 10_000_000
        )

        inspector.currentStatus = GameFilesStatus(
            executableFound: true,
            executableRelativePath: "Game/TmForever.exe",
            fileCount: 10,
            totalBytes: 24_000_000
        )

        let setupURL = URL(fileURLWithPath: "/tmp/tmnationsforever_setup.exe")
        await model.handleImport(setupURL)

        XCTAssertEqual(extractor.extractCalls, 1)
        XCTAssertTrue(importer.importedURLs.isEmpty)
        XCTAssertFalse(model.isUnpacking)
        XCTAssertFalse(model.lastResultFailed)
        XCTAssertEqual(model.unpackProgress, 1.0)
        XCTAssertEqual(model.status.fileCount, 10)
        XCTAssertTrue(model.status.executableFound)
        XCTAssertEqual(logger.openLogPanelCount, 1)

        XCTAssertTrue(logger.lines.contains("[import] detect tmnationsforever_setup.exe: PE32 Inno Setup 5.1.14"))
        XCTAssertTrue(logger.lines.contains("[import] detection: isInstaller=true likelySetup=true"))
        XCTAssertTrue(logger.lines.contains("[import] unpacking Inno Setup installer tmnationsforever_setup.exe (large file, please wait)..."))
        XCTAssertTrue(logger.lines.contains("[import] unpack PASS: files=10 bytes=24000000"))
        XCTAssertTrue(logger.lines.contains("[inno] header ok"))
        XCTAssertTrue(logger.lines.contains("[inno] extracted 10 files"))
        XCTAssertTrue(logger.lines.contains("[import] found TmForever.exe at Game/TmForever.exe"))
    }

    @MainActor
    func testUnpackFailureLogsReasonAndInnoLines() async {
        let inspector = FakeGameFilesInspector(status: .empty)
        let extractor = FakeGameInstallerExtractor()
        let logger = FakeGameFilesLogger()

        extractor.configure(
            describe: "PE32 unknown",
            isInstaller: false,
            result: InnoUnpackResult(
                ok: false,
                files: 0,
                bytes: 0,
                logText: "header ok\nLZMA stream truncated"
            )
        )

        let model = GameFilesModel(
            inspector: inspector,
            importer: FakeGameFileImporter(),
            extractor: extractor,
            logger: logger,
            pollIntervalNanoseconds: 10_000_000
        )

        let setupURL = URL(fileURLWithPath: "/tmp/tmnationsforever_setup.exe")
        await model.handleImport(setupURL)

        XCTAssertEqual(extractor.extractCalls, 1)
        XCTAssertFalse(model.isUnpacking)
        XCTAssertTrue(model.lastResultFailed)
        XCTAssertTrue(model.lastResultMessage.contains("LZMA stream truncated"))
        XCTAssertEqual(logger.openLogPanelCount, 1)
        XCTAssertTrue(logger.lines.contains("[import] detection: isInstaller=false likelySetup=true"))
        XCTAssertTrue(logger.lines.contains("[import] unpack FAILED: LZMA stream truncated"))
        XCTAssertTrue(logger.lines.contains("[inno] LZMA stream truncated"))
        XCTAssertTrue(logger.lines.contains("[import] TmForever.exe not found in Game folder"))
    }

    @MainActor
    func testNonInstallerFileUsesImporterAndSkipsExtractor() async {
        let inspector = FakeGameFilesInspector(
            status: GameFilesStatus(
                executableFound: true,
                executableRelativePath: "Game/TmForever.exe",
                fileCount: 2,
                totalBytes: 256
            )
        )
        let importer = FakeGameFileImporter()
        let extractor = FakeGameInstallerExtractor()
        let logger = FakeGameFilesLogger()

        extractor.configure(
            describe: "plain config",
            isInstaller: false,
            result: InnoUnpackResult(ok: true, files: 0, bytes: 0, logText: "")
        )

        let model = GameFilesModel(
            inspector: inspector,
            importer: importer,
            extractor: extractor,
            logger: logger,
            pollIntervalNanoseconds: 10_000_000
        )

        let fileURL = URL(fileURLWithPath: "/tmp/Nadeo.ini")
        await model.handleImport(fileURL)

        XCTAssertEqual(extractor.extractCalls, 0)
        XCTAssertEqual(importer.importedURLs, [fileURL])
        XCTAssertFalse(model.lastResultFailed)
        XCTAssertEqual(logger.openLogPanelCount, 0)
        XCTAssertTrue(logger.lines.contains("[import] file Nadeo.ini (128 bytes) -> Game/Nadeo.ini"))
    }

    @MainActor
    func testSecondImportWhileUnpackingLogsBusy() async {
        let inspector = FakeGameFilesInspector(status: .empty)
        let extractor = FakeGameInstallerExtractor()
        let logger = FakeGameFilesLogger()

        extractor.configure(
            describe: "PE32 Inno Setup 5.1.14",
            isInstaller: true,
            progressSteps: [InnoProgressInfo(done: 1, total: 2, bytes: 1_000_000, path: "a")],
            result: InnoUnpackResult(ok: true, files: 2, bytes: 2_000_000, logText: "ok"),
            delaySeconds: 0.15
        )

        let model = GameFilesModel(
            inspector: inspector,
            importer: FakeGameFileImporter(),
            extractor: extractor,
            logger: logger,
            pollIntervalNanoseconds: 10_000_000
        )

        let setupURL = URL(fileURLWithPath: "/tmp/tmnationsforever_setup.exe")
        let first = Task { @MainActor in
            await model.handleImport(setupURL)
        }
        try? await Task.sleep(nanoseconds: 30_000_000)
        await model.handleImport(setupURL)
        await first.value

        XCTAssertEqual(extractor.extractCalls, 1)
        XCTAssertTrue(logger.lines.contains("[import] busy: already unpacking"))
    }

    @MainActor
    func testReportImportFailureLogsError() {
        let logger = FakeGameFilesLogger()
        let model = GameFilesModel(
            inspector: FakeGameFilesInspector(status: .empty),
            importer: FakeGameFileImporter(),
            extractor: FakeGameInstallerExtractor(),
            logger: logger
        )

        model.reportImportFailure(FakeImportError.unreadable)

        XCTAssertTrue(model.lastResultFailed)
        XCTAssertTrue(logger.lines.contains("[import] FAILED: file could not be read"))
    }
}
