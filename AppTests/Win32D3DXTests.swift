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
            out.contains("d3dx9_30.dll imports (6): D3DXCheckVersion(implemented) D3DXGetVertexShaderProfile(implemented) D3DXGetDriverLevel(implemented) D3DXFilterTexture(implemented) D3DXCreateTextureFromFileExA(implemented) D3DXNotInTable(unknown)"),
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
        XCTAssertTrue(out.contains("D3DXFilterTexture(implemented)"), out)
        XCTAssertTrue(out.contains("D3DXLoadSurfaceFromMemory(implemented)"), out)
        XCTAssertTrue(out.contains("D3DXLoadSurfaceFromSurface(implemented)"), out)
        XCTAssertTrue(out.contains("D3DXCreateTextureFromFileInMemoryEx(implemented)"), out)
        XCTAssertTrue(out.contains("D3DXVec3Project(arg-count stub)"), out)
        XCTAssertTrue(out.contains("D3DXCompileShader(arg-count stub)"), out)
        XCTAssertTrue(out.contains("D3DXAssembleShader(implemented)"), out)
        XCTAssertTrue(out.contains("D3DXQuaternionSquad(arg-count stub)"), out)
        XCTAssertTrue(out.contains("D3DXPlaneFromPoints(arg-count stub)"), out)
        XCTAssertTrue(out.contains("D3DXPlaneTransform(implemented)"), out)
    }

    func testD3DXAssembleShaderVs20() {
        // 0.15.6: D3DXAssembleShader assembles a small vs_2_0 shader (7 args,
        // D3DX buffer returned through ppShader) and its log line lists the
        // shader source.
        var logBuf = [CChar](repeating: 0, count: 16384)
        var result = [CChar](repeating: 0, count: 1024)
        let ok = logBuf.withUnsafeMutableBufferPointer { lp in
            result.withUnsafeMutableBufferPointer { rp in
                tmnf_win32_set_log(lp.baseAddress, lp.count)
                let r = tmnf_win32_d3dx_assemble_self_test(rp.baseAddress, rp.count)
                return r
            }
        }
        tmnf_win32_set_log(nil, 0)
        let log = String(cString: logBuf)
        let res = String(cString: result)
        XCTAssertEqual(ok, 1, res)
        XCTAssertTrue(res.contains("D3DX assemble self-test PASS"), res)
        XCTAssertTrue(res.contains("first=0xFFFE0200"), res)
        XCTAssertTrue(res.contains("dcl=0x0200001F"), res)
        XCTAssertTrue(res.contains("usage=5"), res)
        XCTAssertTrue(res.contains("def=0x05000051"), res)
        XCTAssertTrue(res.contains("mov=0x02000001"), res)
        XCTAssertTrue(res.contains("src=0x10E40000"), res)
        XCTAssertTrue(res.contains("end=0x0000FFFF"), res)
        XCTAssertTrue(res.contains("tokens=20"), res)
        XCTAssertTrue(res.contains("esp=0x100020"), res)
        // 0.15.9: GetBufferPointer takes no args, returns the pointer in eax
        // and pops only its return address and this (esp back to 0x100008).
        XCTAssertTrue(res.contains("buf_abi=1"), res)
        XCTAssertTrue(res.contains("ptr_esp=0x100008"), res)
        XCTAssertTrue(res.contains("size_esp=0x100008"), res)
        // The handler log line lists the shader source.
        XCTAssertTrue(log.contains("d3dx9_30.dll!D3DXAssembleShader"), log)
        XCTAssertTrue(log.contains("d3dx9_30.dll shader source"), log)
        XCTAssertTrue(log.contains("vs_2_0"), log)
        XCTAssertTrue(log.contains("dcl_position v0"), log)
        XCTAssertTrue(log.contains("mov oPos, v0"), log)
        XCTAssertTrue(log.contains("d3dx9_30.dll!D3DXAssembleShader -> S_OK"), log)
    }

    func testD3DXAssembleShaderVs11DotVersion() {
        // 0.15.7: the game's own shader starts with vs.1.1 (dot form) and
        // uses dcl_position0 / dcl_texcoord0, m4x4, dp4 and mov. Assemble it
        // and translate it with tmnf_translate_dx9_shader.
        var logBuf = [CChar](repeating: 0, count: 32768)
        var result = [CChar](repeating: 0, count: 1024)
        let ok = logBuf.withUnsafeMutableBufferPointer { lp in
            result.withUnsafeMutableBufferPointer { rp in
                tmnf_win32_set_log(lp.baseAddress, lp.count)
                let r = tmnf_win32_d3dx_dot_self_test(rp.baseAddress, rp.count)
                return r
            }
        }
        tmnf_win32_set_log(nil, 0)
        let log = String(cString: logBuf)
        let res = String(cString: result)
        XCTAssertEqual(ok, 1, res)
        XCTAssertTrue(res.contains("D3DX assemble dot self-test PASS"), res)
        XCTAssertTrue(res.contains("first=0xFFFE0101"), res)
        XCTAssertTrue(res.contains("end=0x0000FFFF"), res)
        XCTAssertTrue(res.contains("dcl=2(v0=1,v1=1)"), res)
        XCTAssertTrue(res.contains("m4x4=1"), res)
        XCTAssertTrue(res.contains("dp4=3"), res)
        XCTAssertTrue(res.contains("mov=1"), res)
        XCTAssertTrue(res.contains("translated=1"), res)
        XCTAssertTrue(res.contains("msl=1"), res)
        XCTAssertTrue(res.contains("esp=0x100020"), res)
        // 0.15.9: GetBufferPointer/GetBufferSize take no args and return
        // their value in eax (the game's copy loop gets a valid pointer).
        XCTAssertTrue(res.contains("buf_abi=1"), res)
        XCTAssertTrue(res.contains("ptr_esp=0x100008"), res)
        XCTAssertTrue(res.contains("size_esp=0x100008"), res)
        // The handler log line lists the shader source and returns S_OK.
        XCTAssertTrue(log.contains("d3dx9_30.dll!D3DXAssembleShader"), log)
        XCTAssertTrue(log.contains("vs.1.1"), log)
        XCTAssertTrue(log.contains("dcl_position0 v0"), log)
        XCTAssertTrue(log.contains("m4x4 oPos, v0, c0"), log)
        XCTAssertTrue(log.contains("dp4 oT0.zw, v0, c6"), log)
        XCTAssertTrue(log.contains("d3dx9_30.dll!D3DXAssembleShader -> S_OK"), log)
    }
}
