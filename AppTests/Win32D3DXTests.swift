import XCTest
@testable import TMNFNative

// d3dx9_30.dll tests: exact stdcall arg counts for D3DXCheckVersion and
// D3DXGetVertexShaderProfile (and the pixel profile), plus the arg-count stub
// table and the d3dx9 import log lines. No network.

final class Win32D3DXTests: XCTestCase {
    func testD3DXSelfTestPasses() {
        var buf = [CChar](repeating: 0, count: 1024)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_d3dx_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("D3DX self-test PASS"), log)
        XCTAssertTrue(log.contains("D3DXCheckVersion(32,30)=0x00000000"), log)
        XCTAssertTrue(log.contains("(32,29)=0x80004005"), log)
        XCTAssertTrue(log.contains("vs=\"vs_2_0\""), log)
        XCTAssertTrue(log.contains("ps=\"ps_2_0\""), log)
        XCTAssertTrue(log.contains("stack_ok=1"), log)
    }

    func testD3DXImportsAreLoggedWithHowTheirArgsPop() {
        tmnf_win32_reset(nil)
        var out = ""
        var logBuf = [CChar](repeating: 0, count: 4096)
        logBuf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_set_log(ptr.baseAddress, ptr.count)
            _ = tmnf_win32_register_import("d3dx9_30.dll", "D3DXCheckVersion")
            _ = tmnf_win32_register_import("d3dx9_30.dll", "D3DXGetVertexShaderProfile")
            _ = tmnf_win32_register_import("d3dx9_30.dll", "D3DXCreateTextureFromFileExA")
            _ = tmnf_win32_register_import("d3dx9_30.dll", "D3DXNotInTable")
            tmnf_win32_log_summary()
            out = String(cString: ptr.baseAddress!)
        }
        tmnf_win32_set_log(nil, 0)
        XCTAssertTrue(
            out.contains("d3dx9_30.dll imports (4): D3DXCheckVersion(implemented) D3DXGetVertexShaderProfile(implemented) D3DXCreateTextureFromFileExA(arg-count stub) D3DXNotInTable(unknown)"),
            out
        )
    }
}
