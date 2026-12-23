import XCTest
@testable import TMNFNative

// d3dx9_30.dll tests: exact stdcall arg counts for D3DXCheckVersion,
// D3DXGetVertexShaderProfile, D3DXGetPixelShaderProfile and (0.15.5)
// D3DXGetDriverLevel, plus the arg-count stub table and the d3dx9 import
// log lines. No network.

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
        XCTAssertTrue(log.contains("driver=900"), log)
        XCTAssertTrue(log.contains("stack_ok=1"), log)
        XCTAssertTrue(log.contains("arg_counts=1"), log)
    }

    func testD3DXImportsAreLoggedWithHowTheirArgsPop() {
        tmnf_win32_reset(nil)
        var out = ""
        var logBuf = [CChar](repeating: 0, count: 4096)
        logBuf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_set_log(ptr.baseAddress, ptr.count)
            _ = tmnf_win32_register_import("d3dx9_30.dll", "D3DXCheckVersion")
            _ = tmnf_win32_register_import("d3dx9_30.dll", "D3DXGetVertexShaderProfile")
            _ = tmnf_win32_register_import("d3dx9_30.dll", "D3DXGetDriverLevel")
            _ = tmnf_win32_register_import("d3dx9_30.dll", "D3DXFilterTexture")
            _ = tmnf_win32_register_import("d3dx9_30.dll", "D3DXCreateTextureFromFileExA")
            _ = tmnf_win32_register_import("d3dx9_30.dll", "D3DXNotInTable")
            tmnf_win32_log_summary()
            out = String(cString: ptr.baseAddress!)
        }
        tmnf_win32_set_log(nil, 0)
        XCTAssertTrue(
            out.contains("d3dx9_30.dll imports (6): D3DXCheckVersion(implemented) D3DXGetVertexShaderProfile(implemented) D3DXGetDriverLevel(implemented) D3DXFilterTexture(arg-count stub) D3DXCreateTextureFromFileExA(arg-count stub) D3DXNotInTable(unknown)"),
            out
        )
    }

    func testD3DXGameImportsHaveExactArgCounts() {
        // The 0.15.4 log showed d3dx9 imports still hitting the guessed 4-arg
        // stub (D3DXGetDriverLevel was the 0.15.4 stop). Every d3dx9_30 export
        // the game imports must be either implemented or an arg-count stub,
        // giving the exe's real imports (e.g. D3DXFilterTexture,
        // D3DXLoadSurfaceFromMemory, D3DXVec3Project, D3DXAssembleShader) an
        // exact stdcall pop so the stack stays balanced.
        tmnf_win32_reset(nil)
        var out = ""
        var logBuf = [CChar](repeating: 0, count: 8192)
        let names = [
            "D3DXGetDriverLevel", "D3DXFilterTexture", "D3DXLoadSurfaceFromMemory",
            "D3DXLoadSurfaceFromSurface", "D3DXVec3Project", "D3DXVec3Unproject",
            "D3DXAssembleShader", "D3DXAssembleShaderFromFileA", "D3DXCompileShader",
            "D3DXQuaternionSquad", "D3DXQuaternionBaryCentric", "D3DXPlaneFromPoints",
            "D3DXPlaneTransform", "D3DXCreateFontA", "D3DXCreateTextureFromFileInMemoryEx",
        ]
        logBuf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_set_log(ptr.baseAddress, ptr.count)
            for name in names {
                _ = tmnf_win32_register_import("d3dx9_30.dll", name)
            }
            tmnf_win32_log_summary()
            out = String(cString: ptr.baseAddress!)
        }
        tmnf_win32_set_log(nil, 0)
        XCTAssertTrue(out.contains("d3dx9_30.dll imports (\(names.count)):"), out)
        XCTAssertFalse(out.contains("(unknown)"), out)
        XCTAssertTrue(out.contains("D3DXGetDriverLevel(implemented)"), out)
        XCTAssertTrue(out.contains("D3DXFilterTexture(arg-count stub)"), out)
        XCTAssertTrue(out.contains("D3DXLoadSurfaceFromMemory(arg-count stub)"), out)
        XCTAssertTrue(out.contains("D3DXVec3Project(arg-count stub)"), out)
        XCTAssertTrue(out.contains("D3DXAssembleShader(arg-count stub)"), out)
        XCTAssertTrue(out.contains("D3DXQuaternionSquad(arg-count stub)"), out)
        XCTAssertTrue(out.contains("D3DXPlaneFromPoints(arg-count stub)"), out)
        XCTAssertTrue(out.contains("D3DXPlaneTransform(arg-count stub)"), out)
    }
}
