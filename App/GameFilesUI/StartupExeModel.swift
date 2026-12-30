import Foundation

/// Executable choices shown in the startup menu sheet. The live service uses
/// the Game folder in Documents; tests inject a fake to avoid touching disk.
protocol GameExecutableService: Sendable {
    var gameDirectory: URL { get }
    func executables() -> [URL]
    func selectedExecutable() -> URL?
    @discardableResult
    func selectExecutable(_ url: URL) -> Bool
    func clearSelectedExecutable()
    func launchExecutable() -> URL?
    func importExecutable(from source: URL) throws -> URL
}

struct LiveGameExecutableService: GameExecutableService {
    var gameDirectory: URL { GameFileStore.gameDirectory }

    func executables() -> [URL] {
        GameFileStore.executableFiles()
    }

    func selectedExecutable() -> URL? {
        GameFileStore.selectedExecutable()
    }

    @discardableResult
    func selectExecutable(_ url: URL) -> Bool {
        GameFileStore.selectExecutable(url)
    }

    func clearSelectedExecutable() {
        GameFileStore.clearSelectedExecutable()
    }

    func launchExecutable() -> URL? {
        GameFileStore.launchExecutable()
    }

    func importExecutable(from source: URL) throws -> URL {
        _ = try GameFileStore.importItem(from: source)
        return GameFileStore.gameDirectory.appendingPathComponent(source.lastPathComponent)
    }
}

/// Picks the executable Start runs: TmForever.exe by default, or any .exe in
/// the Game folder chosen from the menu (for example TmForeverLauncher.exe).
@MainActor
final class StartupExeModel: ObservableObject {
    @Published private(set) var executables: [URL] = []
    @Published private(set) var selectedPath: String?
    @Published private(set) var defaultLaunchPath: String?
    @Published private(set) var message = ""
    @Published private(set) var lastOperationFailed = false

    private let service: GameExecutableService

    init(service: GameExecutableService = LiveGameExecutableService()) {
        self.service = service
        refresh()
    }

    func refresh() {
        executables = service.executables()
        selectedPath = service.selectedExecutable().map { displayName(for: $0) }
        defaultLaunchPath = service.launchExecutable().map { displayName(for: $0) }
    }

    func displayName(for url: URL) -> String {
        let root = service.gameDirectory.standardizedFileURL.path
        let path = url.standardizedFileURL.path
        if path.hasPrefix(root + "/") {
            return "Game/" + String(path.dropFirst(root.count + 1))
        }
        return url.lastPathComponent
    }

    var selectedDisplayText: String {
        if let selectedPath { return selectedPath }
        return defaultLaunchPath ?? "Not set"
    }

    var isAutomatic: Bool { selectedPath == nil }

    func isSelected(_ url: URL) -> Bool {
        guard let selected = service.selectedExecutable() else { return false }
        return selected.standardizedFileURL.path == url.standardizedFileURL.path
    }

    func select(_ url: URL) {
        if service.selectExecutable(url) {
            lastOperationFailed = false
            message = "Start will run \(displayName(for: url))."
        } else {
            lastOperationFailed = true
            message = "Could not select \(url.lastPathComponent)."
        }
        refresh()
    }

    func selectDefault() {
        service.clearSelectedExecutable()
        lastOperationFailed = false
        message = "Start will use the default executable."
        refresh()
    }

    func reportChoiceFailure(_ error: Error) {
        lastOperationFailed = true
        message = "Could not choose executable: \(error.localizedDescription)"
    }

    func handleFileChoice(_ source: URL) async {
        let didAccess = source.startAccessingSecurityScopedResource()
        defer { if didAccess { source.stopAccessingSecurityScopedResource() } }

        let root = service.gameDirectory.standardizedFileURL.path
        let path = source.standardizedFileURL.path
        if path.hasPrefix(root + "/"), service.selectExecutable(source) {
            lastOperationFailed = false
            message = "Start will run \(displayName(for: source))."
            refresh()
            return
        }

        do {
            let destination = try service.importExecutable(from: source)
            if service.selectExecutable(destination) {
                lastOperationFailed = false
                message = "Imported and selected \(displayName(for: destination))."
            } else {
                lastOperationFailed = true
                message = "Imported \(source.lastPathComponent), but it is not an executable in the Game folder."
            }
        } catch {
            lastOperationFailed = true
            message = "Could not import \(source.lastPathComponent): \(error.localizedDescription)"
        }
        refresh()
    }
}
