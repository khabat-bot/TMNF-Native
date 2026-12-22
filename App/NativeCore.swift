import Foundation

struct SelfTestResult: Equatable {
    let passed: Bool
    let hleCalled: Bool
    let stopReason: UInt32
    let eax: UInt32
    let ebx: UInt32
    let ecx: UInt32
    let edx: UInt32
    let eip: UInt32
    let eflags: UInt32
    let instructions: UInt64
    let memoryBytes: UInt32
    let codeBytes: UInt32

    var registerLine: String {
        "eax=\(Self.hex(eax)) ebx=\(Self.hex(ebx)) ecx=\(Self.hex(ecx)) edx=\(Self.hex(edx))"
    }

    var executionLine: String {
        "eip=\(Self.hex(eip)) flags=\(Self.hex(eflags)) instructions=\(instructions) stop=\(stopReason) HLE=\(hleCalled ? "called" : "not called")"
    }

    var logLine: String {
        let state = passed ? "PASS" : "FAIL"
        return "[self-test] \(state) - \(registerLine); \(executionLine)"
    }

    var detailsLine: String {
        let mb = memoryBytes / (1024 * 1024)
        return "[core] x86 blob \(codeBytes) bytes, guest memory \(mb) MB, core by rstreefland (tmnf-wasm)"
    }

    static func failedRead() -> SelfTestResult {
        SelfTestResult(
            passed: false,
            hleCalled: false,
            stopReason: 0,
            eax: 0,
            ebx: 0,
            ecx: 0,
            edx: 0,
            eip: 0,
            eflags: 0,
            instructions: 0,
            memoryBytes: 0,
            codeBytes: 0
        )
    }

    private static func hex(_ value: UInt32) -> String {
        String(format: "0x%08X", value)
    }
}

enum NativeCore {
    static func runSelfTest() -> SelfTestResult {
        guard let pointer = tmnf_self_test_run() else {
            return .failedRead()
        }
        let raw = pointer.pointee
        return SelfTestResult(
            passed: raw.passed != 0,
            hleCalled: raw.hle_called == 1,
            stopReason: raw.stop_reason,
            eax: raw.final_eax,
            ebx: raw.final_ebx,
            ecx: raw.final_ecx,
            edx: raw.final_edx,
            eip: raw.final_eip,
            eflags: raw.final_eflags,
            instructions: raw.instructions,
            memoryBytes: raw.memory_bytes,
            codeBytes: raw.code_bytes
        )
    }
}
