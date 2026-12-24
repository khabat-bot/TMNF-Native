import XCTest
@testable import TMNFNative

final class JitArm64Tests: XCTestCase {
    func testArm64JitSelfTestAndBench() {
        let memSize = 16 * 1024 * 1024
        let mem = UnsafeMutableRawPointer.allocate(byteCount: memSize, alignment: 16)
        defer { mem.deallocate() }
        memset(mem, 0, memSize)
        let base = mem.assumingMemoryBound(to: UInt8.self)
        XCTAssertTrue(tmnf_core_init(base, UInt32(memSize)) != 0)

        guard x86_jit_arm64_available() != 0 else {
            // Not arm64, or executable memory is not available (for example an
            // iOS build without a JIT entitlement). The interpreter runs unchanged.
            print("JIT arm64 unavailable here; interpreter path only")
            return
        }

        var buf = [CChar](repeating: 0, count: 4096)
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
        let benchOk = tmnf_jit_arm64_bench(200000, &ipsInterp, &ipsJit, &insns)
        XCTAssertEqual(benchOk, 1)
        XCTAssertGreaterThan(ipsInterp, 0.0)
        XCTAssertGreaterThan(ipsJit, 0.0)
        print("JIT arm64 bench: interp_ips=\(ipsInterp) jit_ips=\(ipsJit) insns=\(insns)")
    }
}
