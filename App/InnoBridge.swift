import Foundation

struct InnoUnpackResult: Equatable {
    let ok: Bool
    let files: Int
    let bytes: UInt64
    let logText: String

    var logLines: [String] {
        logText
            .split(separator: "\n", omittingEmptySubsequences: true)
            .map(String.init)
    }
}

struct InnoProgressInfo {
    let done: UInt32
    let total: UInt32
    let bytes: UInt64
    let path: String
}

enum InnoExtractor {
    static func isInstaller(_ url: URL) -> Bool {
        var isDir: ObjCBool = false
        guard FileManager.default.fileExists(atPath: url.path, isDirectory: &isDir), !isDir.boolValue else {
            return false
        }
        return tmnf_inno_is_installer(url.path) != 0
    }

    static func describe(_ url: URL) -> String {
        var buf = [CChar](repeating: 0, count: 512)
        buf.withUnsafeMutableBufferPointer { buffer in
            _ = tmnf_inno_describe(url.path, buffer.baseAddress, buffer.count)
        }
        return String(cString: buf)
    }

    static func extract(setupURL: URL, to gameRoot: URL) -> InnoUnpackResult {
        guard let pointer = tmnf_inno_extract_setup(setupURL.path, gameRoot.path) else {
            return InnoUnpackResult(
                ok: false,
                files: 0,
                bytes: 0,
                logText: "Inno FAIL: no result"
            )
        }
        let raw = pointer.pointee
        let log: String
        if let cString = tmnf_inno_last_log() {
            log = String(cString: cString)
        } else {
            log = ""
        }
        return InnoUnpackResult(
            ok: raw.ok != 0,
            files: Int(raw.files),
            bytes: raw.bytes,
            logText: log
        )
    }

    static func progress() -> InnoProgressInfo {
        var done: UInt32 = 0
        var total: UInt32 = 0
        var bytes: UInt64 = 0
        var pathBuf = [CChar](repeating: 0, count: 256)
        pathBuf.withUnsafeMutableBufferPointer { buffer in
            tmnf_inno_get_progress(&done, &total, &bytes, buffer.baseAddress, buffer.count)
        }
        return InnoProgressInfo(
            done: done,
            total: total,
            bytes: bytes,
            path: String(cString: pathBuf)
        )
    }
}
