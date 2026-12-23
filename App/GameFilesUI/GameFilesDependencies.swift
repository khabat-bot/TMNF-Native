import Foundation

/// Snapshot of the app-private `Game` folder shown in the Game files sheet.
struct GameFilesStatus: Equatable, Sendable {
    let executableFound: Bool
    let executableRelativePath: String?
    let fileCount: Int
    let totalBytes: Int64

    static let empty = GameFilesStatus(
        executableFound: false,
        executableRelativePath: nil,
        fileCount: 0,
        totalBytes: 0
    )

    var totalMB: Double {
        Double(totalBytes) / 1_000_000.0
    }

    var statusLine: String {
        if executableFound, let path = executableRelativePath {
            return "Installed · TmForever.exe at \(path)"
        }
        return "Not installed · TmForever.exe not found"
    }

    var sizeLine: String {
        String(format: "%d files · %.1f MB", fileCount, totalMB)
    }
}

/// Scans the private `Game` directory for executable presence, count, and size.
protocol GameFilesInspector: Sendable {
    var gameDirectory: URL { get }
    func scan() -> GameFilesStatus
}

/// Imports a plain file or folder into the private `Game` directory.
protocol GameFileImporter: Sendable {
    func importItem(from source: URL) throws -> GameImportResult
}

/// Abstraction over `InnoExtractor` so tests can use a fake extractor and
/// fake progress values without a real installer or disk extraction.
protocol GameInstallerExtractor: Sendable {
    func describe(_ url: URL) -> String
    func isInstaller(_ url: URL) -> Bool
    func extract(setupURL: URL, to gameRoot: URL) -> InnoUnpackResult
    func progress() -> InnoProgressInfo
}

/// Main-actor sink forwarding `[import]` / `[inno]` lines to the game screen log panel.
@MainActor
protocol GameFilesLogger: AnyObject {
    func append(_ line: String)
    func openLogPanel()
}

// MARK: - Live implementations

struct LiveGameFilesInspector: GameFilesInspector {
    var gameDirectory: URL {
        GameFileStore.gameDirectory
    }

    func scan() -> GameFilesStatus {
        let root = GameFileStore.gameDirectory
        let exe = GameFileStore.findExecutable()
        let exePath = exe.map { "Game/\(GameFileStore.relativePath(for: $0))" }

        var count = 0
        var total: Int64 = 0
        let fm = FileManager.default
        if let enumerator = fm.enumerator(
            at: root,
            includingPropertiesForKeys: [.isRegularFileKey, .fileSizeKey],
            options: [.skipsHiddenFiles]
        ) {
            for case let item as URL in enumerator {
                let values = try? item.resourceValues(forKeys: [.isRegularFileKey, .fileSizeKey])
                if values?.isRegularFile == true {
                    count += 1
                    total += Int64(values?.fileSize ?? 0)
                }
            }
        }

        return GameFilesStatus(
            executableFound: exe != nil,
            executableRelativePath: exePath,
            fileCount: count,
            totalBytes: total
        )
    }
}

struct LiveGameFileImporter: GameFileImporter {
    func importItem(from source: URL) throws -> GameImportResult {
        try GameFileStore.importItem(from: source)
    }
}

struct LiveGameInstallerExtractor: GameInstallerExtractor {
    func describe(_ url: URL) -> String {
        InnoExtractor.describe(url)
    }

    func isInstaller(_ url: URL) -> Bool {
        InnoExtractor.isInstaller(url)
    }

    func extract(setupURL: URL, to gameRoot: URL) -> InnoUnpackResult {
        InnoExtractor.extract(setupURL: setupURL, to: gameRoot)
    }

    func progress() -> InnoProgressInfo {
        InnoExtractor.progress()
    }
}

@MainActor
final class LiveGameFilesLogger: GameFilesLogger {
    func append(_ line: String) {
        GameScreenBridge.shared.model?.appendLog(line)
    }

    func openLogPanel() {
        GameScreenBridge.shared.model?.showLog = true
    }
}
