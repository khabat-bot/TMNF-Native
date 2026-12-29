import XCTest
@testable import TMNFNative

final class JitArm64Tests: XCTestCase {
    // One guest memory block for the whole test process: the C core keeps
    // g_tmnf_guest_base (and the JIT's cached pointer) after a test returns,
    // so freeing the buffer between tests made the next JIT test write into
    // unmapped memory.
    private static let guestSize = 16 * 1024 * 1024
    private static var guestMemory: UnsafeMutableRawPointer?

    @discardableResult
    private static func initGuest() -> Bool {
        let mem: UnsafeMutableRawPointer
        if let existing = guestMemory {
            mem = existing
        } else {
            mem = UnsafeMutableRawPointer.allocate(byteCount: guestSize, alignment: 16)
            guestMemory = mem
        }
        memset(mem, 0, guestSize)
        return tmnf_core_init(mem.assumingMemoryBound(to: UInt8.self), UInt32(guestSize)) != 0
    }

    func testArm64JitSelfTestAndBench() {
        XCTAssertTrue(Self.initGuest())

#if targetEnvironment(simulator) && arch(arm64)
        // The simulator runs on the Mac's arm64 memory rules (no debugger is
        // needed for executable pages), so the JIT must be on here and this
        // test must really exercise it in the CI simulator self-test.
        XCTAssertNotEqual(x86_jit_arm64_available(), 0, "the arm64 simulator must run the JIT")
#endif

        guard x86_jit_arm64_available() != 0 else {
            // Not arm64, or executable memory is not available (for example an
            // iOS build without a JIT entitlement). The interpreter runs unchanged.
            print("JIT arm64 unavailable here; interpreter path only")
            return
        }

        var buf = [CChar](repeating: 0, count: 4096)
        print("JIT test: self-test start")
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_jit_arm64_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("JIT arm64 self-test PASS"), log)
        print(log)

        var ipsInterp = 0.0
        var ipsJit = 0.0
        var insns: UInt64 = 0
        print("JIT test: bench start")
        let benchOk = tmnf_jit_arm64_bench(200000, &ipsInterp, &ipsJit, &insns)
        XCTAssertEqual(benchOk, 1)
        XCTAssertGreaterThan(ipsInterp, 0.0)
        XCTAssertGreaterThan(ipsJit, 0.0)
        print("JIT arm64 bench: interp_ips=\(ipsInterp) jit_ips=\(ipsJit) insns=\(insns)")
    }

    func testHookRespectsBudgetFrameStopAndSelfLoop() {
        XCTAssertTrue(Self.initGuest())
        guard x86_jit_arm64_available() != 0 else { return }
        var insns: UInt64 = 0

        XCTAssertEqual(x86_jit_arm64_test_hook_limits(0, 50, &insns), 1)
        XCTAssertGreaterThan(insns, 0)
        XCTAssertLessThanOrEqual(insns, 50)

        XCTAssertEqual(x86_jit_arm64_test_hook_limits(1, 50, &insns), 1)
        XCTAssertEqual(insns, 0, "a frame stop at the entry must run nothing")

        XCTAssertEqual(x86_jit_arm64_test_hook_limits(2, 10000, &insns), 1)
    }

    func testHleStopKeepsHandlerEip() {
        XCTAssertTrue(Self.initGuest())
        guard x86_jit_arm64_available() != 0 else { return }
        var yields: UInt32 = 0
        XCTAssertEqual(x86_jit_arm64_test_hle_stop(&yields), 1,
                       "a 0F 3F handler that stops the run must resume at the eip it set (yields=\(yields))")
        XCTAssertEqual(yields, 20)
    }

    func testHleCallRunsInlineInCompiledBlock() {
        XCTAssertTrue(Self.initGuest())
        guard x86_jit_arm64_available() != 0 else { return }
        var calls: UInt32 = 0
        var declines: UInt32 = 0
        XCTAssertEqual(x86_jit_arm64_test_hle_inline(&calls, &declines), 1,
                       "a CALL to a fast-HLE patched entry must run the handler inline (calls=\(calls) declines=\(declines))")
        XCTAssertEqual(calls, 1)
        XCTAssertEqual(declines, 1)
    }

    func testUnavailableJitReportsOffAndInstallsNoHook() {
        x86_set_jit_hook(nil, nil, nil)
        x86_jit_arm64_test_force_unavailable(1)
        defer { x86_jit_arm64_test_force_unavailable(0) }

        x86_jit_arm64_install_default()
        XCTAssertEqual(x86_jit_arm64_available(), 0)
        XCTAssertEqual(x86_jit_arm64_enabled(), 0)
        XCTAssertEqual(JitDiagnostics.currentStateText, "Off")

        var context: UnsafeMutableRawPointer?
        var execute: TmnfJitExecuteFn?
        var clear: TmnfJitClearFn?
        x86_get_jit_hook(&context, &execute, &clear)
        XCTAssertNil(execute, "the JIT hook must not be installed when memory is not executable")
    }

    func testJitTraceReportsHookSteps() {
        XCTAssertTrue(Self.initGuest())
        guard x86_jit_arm64_available() != 0 else { return }
        defer { x86_jit_arm64_set_log(nil) }
        x86_jit_arm64_test_trace_start()

        var insns: UInt64 = 0
        XCTAssertEqual(x86_jit_arm64_test_hook_limits(0, 50, &insns), 1)
        XCTAssertEqual(x86_jit_arm64_test_trace_contains("hook enter"), 1,
                       "the trace must record hook entries")
        XCTAssertEqual(x86_jit_arm64_test_trace_contains("block run"), 1,
                       "the trace must record executed blocks")
        XCTAssertEqual(x86_jit_arm64_test_trace_contains("compile"), 1,
                       "the trace must record compiled blocks")
    }
}
