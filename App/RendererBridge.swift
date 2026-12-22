import Foundation

struct RenderTestResult: Equatable {
    let passed: Bool
    let shaderOk: Bool
    let pipelineOk: Bool
    let drawOk: Bool
    let width: Int
    let height: Int
    let centerR: UInt32
    let centerG: UInt32
    let centerB: UInt32
    let centerA: UInt32
    let expectedR: UInt32
    let expectedG: UInt32
    let expectedB: UInt32
    let expectedA: UInt32
    let logText: String

    var summaryLine: String {
        let state = passed ? "PASS" : "FAIL"
        return "Metal triangle \(state): center=(\(centerR),\(centerG),\(centerB),\(centerA)) expected=(\(expectedR),\(expectedG),\(expectedB),\(expectedA))"
    }

    var detailLine: String {
        "Metal: shader=\(shaderOk ? "ok" : "fail") pipeline=\(pipelineOk ? "ok" : "fail") draw=\(drawOk ? "ok" : "fail") size=\(width)x\(height)"
    }

    var logLines: [String] {
        logText
            .split(separator: "\n", omittingEmptySubsequences: true)
            .map(String.init)
    }

    static func failedRead() -> RenderTestResult {
        RenderTestResult(
            passed: false,
            shaderOk: false,
            pipelineOk: false,
            drawOk: false,
            width: 0,
            height: 0,
            centerR: 0,
            centerG: 0,
            centerB: 0,
            centerA: 0,
            expectedR: 0,
            expectedG: 0,
            expectedB: 0,
            expectedA: 0,
            logText: "Metal triangle FAIL: no result"
        )
    }
}

enum MetalRenderer {
    static func runSelfTest() -> RenderTestResult {
        guard let pointer = tmnf_metal_self_test_run() else {
            return .failedRead()
        }
        let raw = pointer.pointee
        let log: String
        if let cString = tmnf_metal_last_log() {
            log = String(cString: cString)
        } else {
            log = ""
        }
        return RenderTestResult(
            passed: raw.passed != 0,
            shaderOk: raw.shader_ok != 0,
            pipelineOk: raw.pipeline_ok != 0,
            drawOk: raw.draw_ok != 0,
            width: Int(raw.width),
            height: Int(raw.height),
            centerR: raw.center_r,
            centerG: raw.center_g,
            centerB: raw.center_b,
            centerA: raw.center_a,
            expectedR: raw.expected_r,
            expectedG: raw.expected_g,
            expectedB: raw.expected_b,
            expectedA: raw.expected_a,
            logText: log
        )
    }
}
