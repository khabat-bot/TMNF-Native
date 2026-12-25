import Foundation

/// App-private append-only log file so the startup and game log survive a
/// frozen run or a crash. Written as each line is made; the user can share
/// it after restarting the app. Kept in the app's Documents directory (not
/// exposed to the Files app).
enum PersistentLogFile {
    static var url: URL = defaultURL

    static var defaultURL: URL {
        let directory = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask).first
            ?? FileManager.default.temporaryDirectory
        return directory.appendingPathComponent("TMNF-Native-log.txt")
    }

    static func reset() {
        try? FileManager.default.removeItem(at: url)
    }

    static func append(_ line: String) {
        let data = Data((line + "\n").utf8)
        let manager = FileManager.default
        if !manager.fileExists(atPath: url.path) {
            try? data.write(to: url, options: .atomic)
            return
        }
        guard let handle = try? FileHandle(forWritingTo: url) else { return }
        defer { try? handle.close() }
        _ = try? handle.seekToEnd()
        handle.write(data)
    }

    static func read() -> String {
        (try? String(contentsOf: url, encoding: .utf8)) ?? ""
    }
}
