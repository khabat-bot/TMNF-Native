import Foundation

struct StartupResult: Equatable {
    let passed: Bool
    let usedSynthetic: Bool
    let loaded: Bool
    let entryReached: Bool
    let importsResolved: Int
    let implementedImports: Int
    let calls: Int
    let missingCalls: Int
    let stopReason: UInt32
    let stopEIP: UInt32
    let entryPoint: UInt32
    let imageBase: UInt32
    let preferredBase: UInt32
    let sectionCount: UInt32
    let relocationsApplied: UInt32
    let peBytes: UInt32
    let instructions: UInt64
    let logText: String

    var summaryLine: String {
        let state = passed ? "PASS" : "FAIL"
        let kind = usedSynthetic ? "synthetic import PE" : "imported exe"
        return "Startup \(state) (\(kind)): imports=\(importsResolved) implemented=\(implementedImports) calls=\(calls) missing=\(missingCalls) stop=\(stopReason) instructions=\(instructions)"
    }

    var detailLine: String {
        "PE image \(Self.hex(imageBase)) (preferred \(Self.hex(preferredBase))), entry=\(Self.hex(entryPoint)), sections=\(sectionCount), relocations=\(relocationsApplied), file=\(peBytes) bytes, stop eip=\(Self.hex(stopEIP))"
    }

    var logLines: [String] {
        var lines = logText
            .split(separator: "\n", omittingEmptySubsequences: true)
            .map(String.init)
        lines.append(JitDiagnostics.currentStartupLogLine)
        return lines
    }

    static func failedRead() -> StartupResult {
        StartupResult(
            passed: false,
            usedSynthetic: true,
            loaded: false,
            entryReached: false,
            importsResolved: 0,
            implementedImports: 0,
            calls: 0,
            missingCalls: 0,
            stopReason: 0,
            stopEIP: 0,
            entryPoint: 0,
            imageBase: 0,
            preferredBase: 0,
            sectionCount: 0,
            relocationsApplied: 0,
            peBytes: 0,
            instructions: 0,
            logText: "Startup FAIL: no result"
        )
    }

    private static func hex(_ value: UInt32) -> String {
        String(format: "0x%08X", value)
    }
}

enum StartupRunner {
    static func runSynthetic() -> StartupResult {
        convert(tmnf_startup_run_synthetic())
    }

    static func runImported(exeURL: URL, gameRoot: URL) -> StartupResult {
        convert(tmnf_startup_run_file(exeURL.path, gameRoot.path))
    }

    static func runImported(exeURL: URL, gameRoot: URL, arguments: String) -> StartupResult {
        if arguments.isEmpty {
            return runImported(exeURL: exeURL, gameRoot: gameRoot)
        }
        return convert(tmnf_startup_run_file_args(exeURL.path, gameRoot.path, arguments))
    }

    static func runAtLaunch() -> StartupResult {
        if let exe = GameFileStore.launchExecutable() {
            let root = GameFileStore.gameDirectory
            GameDisplayMode.prepare(gameRoot: root)
            return runImported(exeURL: exe, gameRoot: root)
        }
        return runSynthetic()
    }

    private static func convert(_ pointer: UnsafePointer<TmnfStartupResult>?) -> StartupResult {
        guard let pointer else { return .failedRead() }
        let raw = pointer.pointee
        let log: String
        if let cString = tmnf_startup_last_log() {
            log = String(cString: cString)
        } else {
            log = ""
        }
        return StartupResult(
            passed: raw.passed != 0,
            usedSynthetic: raw.used_synthetic != 0,
            loaded: raw.loaded != 0,
            entryReached: raw.entry_reached != 0,
            importsResolved: Int(raw.imports_resolved),
            implementedImports: Int(raw.implemented_imports),
            calls: Int(raw.calls),
            missingCalls: Int(raw.missing_calls),
            stopReason: raw.stop_reason,
            stopEIP: raw.stop_eip,
            entryPoint: raw.entry_point,
            imageBase: raw.image_base,
            preferredBase: raw.preferred_base,
            sectionCount: raw.section_count,
            relocationsApplied: raw.relocations_applied,
            peBytes: raw.pe_bytes,
            instructions: raw.instructions,
            logText: log
        )
    }
}
