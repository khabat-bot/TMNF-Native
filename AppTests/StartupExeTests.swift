import XCTest
@testable import TMNFNative

// Startup executable chooser tests. A fake service keeps the Game folder in
// memory, so no real executable or Documents folder is touched.

private final class FakeGameExecutableService: GameExecutableService, @unchecked Sendable {
    let gameDirectory = URL(fileURLWithPath: "/tmp/tmnf-game")
    var files: [URL] = []
    var selected: URL?
    var defaultLaunch: URL?
    var importedSources: [URL] = []
    var importError: Error?

    func executables() -> [URL] { files }

    func selectedExecutable() -> URL? { selected }

    @discardableResult
    func selectExecutable(_ url: URL) -> Bool {
        guard files.contains(url) else { return false }
        selected = url
        return true
    }

    func clearSelectedExecutable() { selected = nil }

    func launchExecutable() -> URL? { selected ?? defaultLaunch }

    func importExecutable(from source: URL) throws -> URL {
        if let importError { throw importError }
        importedSources.append(source)
        let dest = gameDirectory.appendingPathComponent(source.lastPathComponent)
        if !files.contains(dest) { files.append(dest) }
        return dest
    }
}

@MainActor
final class StartupExeTests: XCTestCase {
    func testListsExecutablesAndDefaultLaunch() {
        let service = FakeGameExecutableService()
        let gameExe = service.gameDirectory.appendingPathComponent("TmForever.exe")
        let launcher = service.gameDirectory.appendingPathComponent("TmForeverLauncher.exe")
        service.files = [gameExe, launcher]
        service.defaultLaunch = gameExe

        let model = StartupExeModel(service: service)
        XCTAssertEqual(model.executables, [gameExe, launcher])
        XCTAssertTrue(model.isAutomatic)
        XCTAssertEqual(model.selectedDisplayText, "Game/TmForever.exe")
        XCTAssertEqual(model.displayName(for: launcher), "Game/TmForeverLauncher.exe")
    }

    func testSelectingLauncherUpdatesSelection() {
        let service = FakeGameExecutableService()
        let gameExe = service.gameDirectory.appendingPathComponent("TmForever.exe")
        let launcher = service.gameDirectory.appendingPathComponent("TmForeverLauncher.exe")
        service.files = [gameExe, launcher]
        service.defaultLaunch = gameExe
        let model = StartupExeModel(service: service)

        model.select(launcher)
        XCTAssertFalse(model.isAutomatic)
        XCTAssertEqual(model.selectedPath, "Game/TmForeverLauncher.exe")
        XCTAssertEqual(model.selectedDisplayText, "Game/TmForeverLauncher.exe")
        XCTAssertTrue(model.isSelected(launcher))
        XCTAssertFalse(model.isSelected(gameExe))
        XCTAssertTrue(model.message.contains("TmForeverLauncher.exe"))

        model.selectDefault()
        XCTAssertTrue(model.isAutomatic)
        XCTAssertNil(service.selected)
        XCTAssertEqual(model.selectedDisplayText, "Game/TmForever.exe")
    }

    func testChoosingExternalExeImportsAndSelectsIt() async {
        let service = FakeGameExecutableService()
        let gameExe = service.gameDirectory.appendingPathComponent("TmForever.exe")
        service.files = [gameExe]
        service.defaultLaunch = gameExe
        let model = StartupExeModel(service: service)
        let source = URL(fileURLWithPath: "/tmp/CustomLauncher.exe")

        await model.handleFileChoice(source)
        XCTAssertEqual(service.importedSources, [source])
        let dest = service.gameDirectory.appendingPathComponent("CustomLauncher.exe")
        XCTAssertEqual(service.selected, dest)
        XCTAssertEqual(model.selectedDisplayText, "Game/CustomLauncher.exe")
        XCTAssertFalse(model.lastOperationFailed)
        XCTAssertTrue(model.message.contains("Imported and selected"))
    }

    func testChoosingExeAlreadyInGameFolderSelectsWithoutCopy() async {
        let service = FakeGameExecutableService()
        let launcher = service.gameDirectory.appendingPathComponent("TmForeverLauncher.exe")
        service.files = [launcher]
        let model = StartupExeModel(service: service)

        await model.handleFileChoice(launcher)
        XCTAssertTrue(service.importedSources.isEmpty)
        XCTAssertEqual(service.selected, launcher)
        XCTAssertEqual(model.selectedDisplayText, "Game/TmForeverLauncher.exe")
    }

    func testImportFailureIsShown() async {
        let service = FakeGameExecutableService()
        service.importError = NSError(domain: "test", code: 1,
                                      userInfo: [NSLocalizedDescriptionKey: "disk full"])
        let model = StartupExeModel(service: service)

        await model.handleFileChoice(URL(fileURLWithPath: "/tmp/Bad.exe"))
        XCTAssertTrue(model.lastOperationFailed)
        XCTAssertTrue(model.message.contains("disk full"))
    }
}
