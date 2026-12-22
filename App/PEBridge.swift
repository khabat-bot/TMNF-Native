import Foundation

struct PeSelfTestResult: Equatable {
    let passed: Bool
    let loaded: Bool
    let entryReached: Bool
    let hleCalled: Bool
    let refusedBadPe: Bool
    let hleNumber: UInt32
    let callEax: UInt32
    let callEbx: UInt32
    let callEcx: UInt32
    let callEdx: UInt32
    let stopReason: UInt32
    let instructions: UInt64
    let entryPoint: UInt32
    let imageBase: UInt32
    let preferredBase: UInt32
    let sectionCount: UInt32
    let relocationsApplied: UInt32
    let peBytes: UInt32
    let logText: String

    var summaryLine: String {
        let status = passed ? "PASS" : "FAIL"
        let reached = entryReached ? "reached" : "not reached"
        return "PE self-test \(status): loaded=\(loaded ? "yes" : "no"), entry=\(reached), HLE=#\(hleNumber), args=(\(Self.hex(callEax)),\(Self.hex(callEbx)),\(Self.hex(callEcx)),\(Self.hex(callEdx))), stop=\(stopReason), instructions=\(instructions)"
    }

    var detailLine: String {
        "PE image \(Self.hex(imageBase)) (preferred \(Self.hex(preferredBase))), entry=\(Self.hex(entryPoint)), sections=\(sectionCount), relocations=\(relocationsApplied), file=\(peBytes) bytes, bad PE refused=\(refusedBadPe ? "yes" : "no")"
    }

    var logLines: [String] {
        logText
            .split(separator: "\n", omittingEmptySubsequences: true)
            .map(String.init)
    }

    static func failedRead() -> PeSelfTestResult {
        PeSelfTestResult(
            passed: false,
            loaded: false,
            entryReached: false,
            hleCalled: false,
            refusedBadPe: false,
            hleNumber: 0,
            callEax: 0,
            callEbx: 0,
            callEcx: 0,
            callEdx: 0,
            stopReason: 0,
            instructions: 0,
            entryPoint: 0,
            imageBase: 0,
            preferredBase: 0,
            sectionCount: 0,
            relocationsApplied: 0,
            peBytes: 0,
            logText: "PE self-test FAIL: no result"
        )
    }

    private static func hex(_ value: UInt32) -> String {
        String(format: "0x%08X", value)
    }
}

enum PELoader {
    static func runSelfTest() -> PeSelfTestResult {
        guard let pointer = tmnf_pe_self_test_run() else {
            return .failedRead()
        }
        let raw = pointer.pointee
        let log: String
        if let cString = tmnf_pe_last_log() {
            log = String(cString: cString)
        } else {
            log = ""
        }
        return PeSelfTestResult(
            passed: raw.passed != 0,
            loaded: raw.loaded != 0,
            entryReached: raw.entry_reached != 0,
            hleCalled: raw.hle_called != 0,
            refusedBadPe: raw.refused_bad_pe != 0,
            hleNumber: raw.hle_number,
            callEax: raw.call_eax,
            callEbx: raw.call_ebx,
            callEcx: raw.call_ecx,
            callEdx: raw.call_edx,
            stopReason: raw.stop_reason,
            instructions: raw.instructions,
            entryPoint: raw.entry_point,
            imageBase: raw.image_base,
            preferredBase: raw.preferred_base,
            sectionCount: raw.section_count,
            relocationsApplied: raw.relocations_applied,
            peBytes: raw.pe_bytes,
            logText: log
        )
    }
}
