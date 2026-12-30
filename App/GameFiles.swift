import Foundation
import UniformTypeIdentifiers

struct GameImportResult {
    let name: String
    let bytes: Int64
    let destination: String
    let isDirectory: Bool
}

enum GameFileStore {
    static var gameDirectory: URL { resolvedGameDirectory }

    /// Resolves the game folder in Documents, so the Files app shows it at
    /// On My iPhone > TMNF-Native > TMNFNative > Game (UIFileSharingEnabled
    /// and LSSupportsOpeningDocumentsInPlace are set in project.yml).
    /// The old app-private Application Support/TMNFNative/Game folder is
    /// moved here once, with a rename and no copy.
    private static let resolvedGameDirectory: URL = {
        let fm = FileManager.default
        let docs = fm.urls(for: .documentDirectory, in: .userDomainMask).first
            ?? fm.temporaryDirectory
        let dir = docs.appendingPathComponent("TMNFNative/Game", isDirectory: true)
        let support = fm.urls(for: .applicationSupportDirectory, in: .userDomainMask).first?
            .appendingPathComponent("TMNFNative/Game", isDirectory: true)
        migrateIfNeeded(from: support, to: dir, fm: fm)
        try? fm.createDirectory(at: dir, withIntermediateDirectories: true)
        return dir
    }()

    /// Moves the old game folder into Documents once. Safe to call on every
    /// launch: when the old folder is gone it does nothing. If the move fails,
    /// the old folder stays in place and the move is tried again next launch.
    static func migrateIfNeeded(from old: URL?, to new: URL, fm: FileManager = .default) {
        guard let old else { return }
        let oldPath = old.standardizedFileURL.path
        let newPath = new.standardizedFileURL.path
        guard oldPath != newPath, fm.fileExists(atPath: oldPath) else { return }
        do {
            if fm.fileExists(atPath: newPath) {
                try mergeMove(from: old, to: new, fm: fm)
            } else {
                try fm.createDirectory(at: new.deletingLastPathComponent(), withIntermediateDirectories: true)
                try fm.moveItem(at: old, to: new)
            }
        } catch {
            // Keep the old folder so the next launch can retry the move.
        }
    }

    /// Merges a leftover old folder into the new one using moves only, so no
    /// file is duplicated. Files are moved when the target is missing; old
    /// copies with an existing target are removed to leave one copy.
    private static func mergeMove(from source: URL, to destination: URL, fm: FileManager) throws {
        try fm.createDirectory(at: destination, withIntermediateDirectories: true)
        let items = try fm.contentsOfDirectory(at: source, includingPropertiesForKeys: [.isDirectoryKey], options: [])
        for item in items {
            let target = destination.appendingPathComponent(item.lastPathComponent)
            let isDir = (try? item.resourceValues(forKeys: [.isDirectoryKey]).isDirectory) ?? false
            if fm.fileExists(atPath: target.path) {
                let targetIsDir = (try? target.resourceValues(forKeys: [.isDirectoryKey]).isDirectory) ?? false
                if isDir && targetIsDir {
                    try mergeMove(from: item, to: target, fm: fm)
                } else {
                    try fm.removeItem(at: item)
                }
            } else {
                try fm.moveItem(at: item, to: target)
            }
        }
        try fm.removeItem(at: source)
    }

    static func importItem(from source: URL) throws -> GameImportResult {
        let fm = FileManager.default
        let didAccess = source.startAccessingSecurityScopedResource()
        defer { if didAccess { source.stopAccessingSecurityScopedResource() } }

        let isDir = (try? source.resourceValues(forKeys: [.isDirectoryKey]).isDirectory) ?? false
        let name = source.lastPathComponent
        let destRoot = gameDirectory
        let sourceSize = directorySize(source)

        if isDir {
            try copyFolderContents(from: source, to: destRoot)
            return GameImportResult(
                name: name,
                bytes: sourceSize,
                destination: "Game/ (folder contents copied to Documents)",
                isDirectory: true
            )
        } else {
            let dest = destRoot.appendingPathComponent(name)
            if fm.fileExists(atPath: dest.path) { try fm.removeItem(at: dest) }
            try fm.copyItem(at: source, to: dest)
            return GameImportResult(
                name: name,
                bytes: sourceSize,
                destination: "Game/\(name)",
                isDirectory: false
            )
        }
    }

    private static let selectedExecutableKey = "tmnf.launch.executable"

    static func isExecutableFile(_ url: URL) -> Bool {
        guard url.pathExtension.caseInsensitiveCompare("exe") == .orderedSame else { return false }
        let values = try? url.resourceValues(forKeys: [.isRegularFileKey])
        return values?.isRegularFile ?? FileManager.default.fileExists(atPath: url.path)
    }

    /// Executable files in the Game folder, with the game and its launcher
    /// first so the usual choices are at the top of the menu sheet.
    static func executableFiles() -> [URL] {
        let fm = FileManager.default
        let keys: [URLResourceKey] = [.isRegularFileKey, .nameKey]
        guard let enumerator = fm.enumerator(
            at: gameDirectory,
            includingPropertiesForKeys: keys,
            options: [.skipsHiddenFiles]
        ) else { return [] }
        var found: [URL] = []
        for case let url as URL in enumerator {
            if isExecutableFile(url) { found.append(url) }
        }
        let preferred = ["tmforever.exe", "tmforeverlauncher.exe"]
        func rank(_ url: URL) -> Int {
            preferred.firstIndex(of: url.lastPathComponent.lowercased()) ?? preferred.count
        }
        return found.sorted { a, b in
            let ra = rank(a), rb = rank(b)
            if ra != rb { return ra < rb }
            return relativePath(for: a).localizedCaseInsensitiveCompare(relativePath(for: b)) == .orderedAscending
        }
    }

    /// The executable the user picked in the startup menu, when it is still in
    /// the Game folder. It is kept as a relative path so the Documents folder
    /// can move without breaking the choice.
    static func selectedExecutable() -> URL? {
        guard let rel = UserDefaults.standard.string(forKey: selectedExecutableKey), !rel.isEmpty else {
            return nil
        }
        let url = gameDirectory.appendingPathComponent(rel)
        return isExecutableFile(url) ? url : nil
    }

    /// Saves the executable to run on Start. Returns false for a file that is
    /// not an .exe inside the Game folder.
    @discardableResult
    static func selectExecutable(_ url: URL) -> Bool {
        let root = gameDirectory.standardizedFileURL.path
        let path = url.standardizedFileURL.path
        guard path.hasPrefix(root + "/"), isExecutableFile(url) else { return false }
        let rel = String(path.dropFirst(root.count + 1))
        UserDefaults.standard.set(rel, forKey: selectedExecutableKey)
        return true
    }

    static func clearSelectedExecutable() {
        UserDefaults.standard.removeObject(forKey: selectedExecutableKey)
    }

    /// The exe Start runs: the chosen one, otherwise TmForever.exe.
    static func launchExecutable() -> URL? {
        selectedExecutable() ?? findExecutable()
    }

    static func findExecutable() -> URL? {
        let fm = FileManager.default
        let top = gameDirectory.appendingPathComponent("TmForever.exe")
        if fm.fileExists(atPath: top.path) { return top }

        let keys: [URLResourceKey] = [.isRegularFileKey, .nameKey]
        guard let enumerator = fm.enumerator(at: gameDirectory, includingPropertiesForKeys: keys) else {
            return nil
        }
        for case let url as URL in enumerator {
            if url.lastPathComponent.caseInsensitiveCompare("TmForever.exe") == .orderedSame {
                return url
            }
        }
        return nil
    }

    static func relativePath(for url: URL) -> String {
        let root = gameDirectory.path
        let path = url.path
        if path.hasPrefix(root + "/") {
            return String(path.dropFirst(root.count + 1))
        }
        return url.lastPathComponent
    }

    static func fileSize(_ url: URL) -> Int64 {
        let values = try? url.resourceValues(forKeys: [.fileSizeKey, .totalFileSizeKey])
        return Int64(values?.totalFileSize ?? values?.fileSize ?? 0)
    }

    private static func directorySize(_ url: URL) -> Int64 {
        let fm = FileManager.default
        let isDir = (try? url.resourceValues(forKeys: [.isDirectoryKey]).isDirectory) ?? false
        if !isDir { return fileSize(url) }
        guard let enumerator = fm.enumerator(
            at: url,
            includingPropertiesForKeys: [.isRegularFileKey, .fileSizeKey],
            options: [.skipsHiddenFiles]
        ) else { return 0 }
        var total: Int64 = 0
        for case let item as URL in enumerator {
            let values = try? item.resourceValues(forKeys: [.isRegularFileKey, .fileSizeKey])
            if values?.isRegularFile == true {
                total += Int64(values?.fileSize ?? 0)
            }
        }
        return total
    }

    private static func copyFolderContents(from source: URL, to destination: URL) throws {
        let fm = FileManager.default
        try fm.createDirectory(at: destination, withIntermediateDirectories: true)
        let items = try fm.contentsOfDirectory(
            at: source,
            includingPropertiesForKeys: [.isDirectoryKey],
            options: []
        )
        for item in items {
            let target = destination.appendingPathComponent(item.lastPathComponent)
            let isDir = (try? item.resourceValues(forKeys: [.isDirectoryKey]).isDirectory) ?? false
            if fm.fileExists(atPath: target.path) {
                try fm.removeItem(at: target)
            }
            if isDir {
                try copyFolderContents(from: item, to: target)
            } else {
                try fm.copyItem(at: item, to: target)
            }
        }
    }
}

enum LogFileExporter {
    static func write(_ lines: [String]) -> URL? {
        let text = lines.joined(separator: "\n") + "\n"
        let url = FileManager.default.temporaryDirectory.appendingPathComponent("TMNF-Native-log.txt")
        do {
            try text.write(to: url, atomically: true, encoding: .utf8)
            return url
        } catch {
            return nil
        }
    }
}
