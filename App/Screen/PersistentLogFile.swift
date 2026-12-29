import Foundation

/// App-private append-only log file so the startup and game log survive a
/// frozen run or a crash. Written as each batch of lines is made; the user can
/// share it after restarting the app. Kept in the app's Documents directory
/// (not exposed to the Files app).
enum PersistentLogFile {
    private static let lock = NSLock()
    private static var handle: FileHandle?
    private static var handleURL: URL?

    static var defaultURL: URL {
        let directory = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask).first
            ?? FileManager.default.temporaryDirectory
        return directory.appendingPathComponent("TMNF-Native-log.txt")
    }

    private static var storedURL: URL = defaultURL

    static var url: URL {
        get {
            lock.lock()
            defer { lock.unlock() }
            return storedURL
        }
        set {
            lock.lock()
            if newValue != storedURL {
                try? handle?.close()
                handle = nil
                handleURL = nil
                storedURL = newValue
            }
            lock.unlock()
        }
    }

    static func reset() {
        lock.lock()
        let target = storedURL
        let current = handle
        handle = nil
        handleURL = nil
        lock.unlock()
        try? current?.close()
        try? FileManager.default.removeItem(at: target)
    }

    static func append(_ line: String) {
        append([line])
    }

    /// Appends a batch with one file open/seek/write. The game log used to
    /// open and close the file for every line (thousands per frame during a
    /// level); batching keeps the frame loop and main thread free.
    static func append(_ lines: [String]) {
        guard !lines.isEmpty else { return }
        let data = Data((lines.joined(separator: "\n") + "\n").utf8)
        lock.lock()
        defer { lock.unlock() }
        if handle == nil || handleURL != storedURL {
            try? handle?.close()
            handle = nil
            handleURL = nil
            let manager = FileManager.default
            if !manager.fileExists(atPath: storedURL.path) {
                try? Data().write(to: storedURL, options: .atomic)
            }
            guard let opened = try? FileHandle(forWritingTo: storedURL) else { return }
            handle = opened
            handleURL = storedURL
        }
        guard let current = handle else { return }
        _ = try? current.seekToEnd()
        current.write(data)
    }

    static func read() -> String {
        lock.lock()
        let target = handleURL ?? storedURL
        lock.unlock()
        return (try? String(contentsOf: target, encoding: .utf8)) ?? ""
    }
}
