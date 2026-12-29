import XCTest
@testable import TMNFNative

final class GameFilesMigrationTests: XCTestCase {
    private func makeTempDir() throws -> URL {
        let dir = FileManager.default.temporaryDirectory
            .appendingPathComponent("tmnf-migration-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        return dir
    }

    func testMoveOldGameFolderToDocuments() throws {
        let fm = FileManager.default
        let root = try makeTempDir()
        defer { try? fm.removeItem(at: root) }
        let old = root.appendingPathComponent("Library/Application Support/TMNFNative/Game", isDirectory: true)
        let new = root.appendingPathComponent("Documents/TMNFNative/Game", isDirectory: true)
        try fm.createDirectory(at: old.appendingPathComponent("GameData/Skins"), withIntermediateDirectories: true)
        try Data("exe".utf8).write(to: old.appendingPathComponent("TmForever.exe"))
        try Data("skin".utf8).write(to: old.appendingPathComponent("GameData/Skins/a.dds"))

        GameFileStore.migrateIfNeeded(from: old, to: new)

        XCTAssertFalse(fm.fileExists(atPath: old.path))
        XCTAssertEqual(try Data(contentsOf: new.appendingPathComponent("TmForever.exe")), Data("exe".utf8))
        XCTAssertEqual(try Data(contentsOf: new.appendingPathComponent("GameData/Skins/a.dds")), Data("skin".utf8))

        // Running again does nothing and keeps the moved files.
        GameFileStore.migrateIfNeeded(from: old, to: new)
        XCTAssertEqual(try Data(contentsOf: new.appendingPathComponent("TmForever.exe")), Data("exe".utf8))
    }

    func testFreshInstallCreatesNothingWhenOldIsMissing() throws {
        let fm = FileManager.default
        let root = try makeTempDir()
        defer { try? fm.removeItem(at: root) }
        let old = root.appendingPathComponent("Library/Application Support/TMNFNative/Game", isDirectory: true)
        let new = root.appendingPathComponent("Documents/TMNFNative/Game", isDirectory: true)

        GameFileStore.migrateIfNeeded(from: old, to: new)

        XCTAssertFalse(fm.fileExists(atPath: new.path))
        XCTAssertFalse(fm.fileExists(atPath: old.path))
    }

    func testLeftoverOldFolderMergesWithoutDuplicates() throws {
        let fm = FileManager.default
        let root = try makeTempDir()
        defer { try? fm.removeItem(at: root) }
        let old = root.appendingPathComponent("Library/Application Support/TMNFNative/Game", isDirectory: true)
        let new = root.appendingPathComponent("Documents/TMNFNative/Game", isDirectory: true)
        try fm.createDirectory(at: old.appendingPathComponent("GameData"), withIntermediateDirectories: true)
        try fm.createDirectory(at: new.appendingPathComponent("GameData"), withIntermediateDirectories: true)
        try Data("same".utf8).write(to: old.appendingPathComponent("TmForever.exe"))
        try Data("same".utf8).write(to: new.appendingPathComponent("TmForever.exe"))
        try Data("old-only".utf8).write(to: old.appendingPathComponent("GameData/old.ini"))
        try Data("new-only".utf8).write(to: new.appendingPathComponent("GameData/new.ini"))

        GameFileStore.migrateIfNeeded(from: old, to: new)

        XCTAssertFalse(fm.fileExists(atPath: old.path))
        XCTAssertEqual(try Data(contentsOf: new.appendingPathComponent("TmForever.exe")), Data("same".utf8))
        XCTAssertEqual(try Data(contentsOf: new.appendingPathComponent("GameData/old.ini")), Data("old-only".utf8))
        XCTAssertEqual(try Data(contentsOf: new.appendingPathComponent("GameData/new.ini")), Data("new-only".utf8))
    }
}
