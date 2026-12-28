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
        // 0.16.39: D3DXLoadSurfaceFromFileInMemory is stdcall with 9 args (@36),
        // not 8: its pop must return esp to 0x100000 + 10*4.
        XCTAssertTrue(log.contains("surffilemem_esp=0x100028"), log)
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
            "D3DXLoadSurfaceFromFileInMemory",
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
        XCTAssertTrue(out.contains("D3DXLoadSurfaceFromFileInMemory(implemented)"), out)
        XCTAssertTrue(out.contains("D3DXLoadSurfaceFromSurface(implemented)"), out)
        XCTAssertTrue(out.contains("D3DXCreateTextureFromFileInMemoryEx(implemented)"), out)
        XCTAssertTrue(out.contains("D3DXVec3Project(arg-count stub)"), out)
        XCTAssertTrue(out.contains("D3DXCompileShader(implemented)"), out)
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

    func testD3DXCompileShaderRealSuccessAndSyntaxError() {
        // 0.16.0: D3DXCompileShader assembles the game's vs_1_1 / ps_1_1
        // source with all 10 args popped, sets ppShader and the constant
        // table, fills the error buffer and returns a failure with a null
        // shader on a syntax error, and logs bytes + shader version.
        var buf = [CChar](repeating: 0, count: 2048)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_d3dx_compile_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("D3DX compile self-test PASS"), log)
        XCTAssertTrue(log.contains("vs_ok=1"), log)
        XCTAssertTrue(log.contains("ps_ok=1"), log)
        XCTAssertTrue(log.contains("err_ok=1"), log)
        XCTAssertTrue(log.contains("prof_ok=1"), log)
        XCTAssertTrue(log.contains("size_ok=1"), log)
        XCTAssertTrue(log.contains("ver_ok=1"), log)
        XCTAssertTrue(log.contains("comment_ok=1"), log)
        XCTAssertTrue(log.contains("table_ok=1"), log)
        XCTAssertTrue(log.contains("esp_ok=1"), log)
        XCTAssertTrue(log.contains("log_ok=1"), log)
        XCTAssertTrue(log.contains("bad_hr=0x8876086C"), log)
        XCTAssertTrue(log.contains("bad_null=1"), log)
    }

    func testD3DXMathDispatchPopsArgsAndReturnsFloats() {
        // 0.16.0: identity/multiply/transpose/perspective/ortho matrices and
        // Vec2/Vec3/Vec4 normalize/add/subtract/scale/lerp/transform calls
        // pop their exact args; Length/Dot/Determinant return in ST(0).
        var buf = [CChar](repeating: 0, count: 1024)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_d3dx_math_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("D3DX math self-test PASS"), log)
        XCTAssertTrue(log.contains("esp_ok=1"), log)
        XCTAssertTrue(log.contains("mat_ok=1"), log)
        XCTAssertTrue(log.contains("vec_ok=1"), log)
        XCTAssertTrue(log.contains("fpu_ok=1"), log)
    }

    func testD3DXDeclaratorAndBufferCalls() {
        // 0.16.0: FVF <-> declarator conversion, declaration length and
        // vertex size, FVF vertex size, and D3DXCreateBuffer.
        var buf = [CChar](repeating: 0, count: 1024)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_d3dx_decl_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("D3DX decl self-test PASS"), log)
        XCTAssertTrue(log.contains("decl_ok=1"), log)
        XCTAssertTrue(log.contains("len_ok=1"), log)
        XCTAssertTrue(log.contains("vsize_ok=1"), log)
        XCTAssertTrue(log.contains("fvf_ok=1"), log)
        XCTAssertTrue(log.contains("xyzB1=1"), log)
        XCTAssertTrue(log.contains("buf_ok=1"), log)
        XCTAssertTrue(log.contains("esp_ok=1"), log)
    }

    func testD3DXTextureMeshAndPoolCalls() {
        // 0.16.0: D3DXCreateTexture is real, cube/volume forward to the
        // device (E_NOTIMPL, null out), the mesh objects answer the
        // ID3DXMesh getters/locks, and D3DXCreateEffectPool returns an object.
        var buf = [CChar](repeating: 0, count: 1024)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_d3dx_resource_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("D3DX resource self-test PASS"), log)
        XCTAssertTrue(log.contains("tex_ok=1"), log)
        XCTAssertTrue(log.contains("cube_ok=1"), log)
        XCTAssertTrue(log.contains("vol_ok=1"), log)
        XCTAssertTrue(log.contains("pool_ok=1"), log)
        XCTAssertTrue(log.contains("mesh_ok=1"), log)
        XCTAssertTrue(log.contains("mesh_decl_ok=1"), log)
        XCTAssertTrue(log.contains("esp_ok=1"), log)
    }

    func testD3DXPS11AssemblyGaps() {
        // 0.16.1: the game's two ps_1.1 shaders use a leading + on a line,
        // attached _bx2 source modifiers and the 1-r0 complement form; both
        // assemble to real ps_1_1 bytecode (version token 0xFFFF0101).
        var buf = [CChar](repeating: 0, count: 1024)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_d3dx_ps11_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("D3DX ps11 self-test PASS"), log)
        XCTAssertTrue(log.contains("one_ok=1"), log)
        XCTAssertTrue(log.contains("two_ok=1"), log)
        XCTAssertTrue(log.contains("asm_ok=1"), log)
        XCTAssertTrue(log.contains("esp_ok=1"), log)
        XCTAssertTrue(log.contains("version=0xFFFF0101"), log)
    }

    func testD3DXCompileShaderHLSLPS20() {
        // 0.16.1: D3DXCompileShader compiles a small HLSL ps_2_0 shader with
        // #define, struct input, sampler2D and tex2D to real ps_2_0 bytecode
        // (first token 0xFFFF0200), logs the source, and fails cleanly with a
        // null shader and error buffer on a broken HLSL source.
        var buf = [CChar](repeating: 0, count: 1024)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_d3dx_hlsl_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("D3DX hlsl self-test PASS"), log)
        XCTAssertTrue(log.contains("hlsl_ok=1"), log)
        XCTAssertTrue(log.contains("err_ok=1"), log)
        XCTAssertTrue(log.contains("esp_ok=1"), log)
        XCTAssertTrue(log.contains("log_ok=1"), log)
        XCTAssertTrue(log.contains("bad_hr=0x8876086C"), log)
        XCTAssertTrue(log.contains("bad_null=1"), log)
        XCTAssertTrue(log.contains("version=0xFFFF0200"), log)
    }

    func testD3DXCompileShaderRealGameShaders() {
        // 0.16.2: all 5 of the game's real HLSL ps_2_0 pixel shaders compile
        // through D3DXCompileShader to ps_2_0 bytecode (0xFFFF0200 ... END)
        // and each compiled shader translates through TMNFShader.c to Metal.
        // A broken HLSL source still fails with a null shader and an error
        // buffer.
        var buf = [CChar](repeating: 0, count: 2048)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_d3dx_hlsl_real_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("D3DX hlsl real self-test PASS"), log)
        XCTAssertTrue(log.contains("s1_ok=1"), log)
        XCTAssertTrue(log.contains("s2_ok=1"), log)
        XCTAssertTrue(log.contains("s3_ok=1"), log)
        XCTAssertTrue(log.contains("s4_ok=1"), log)
        XCTAssertTrue(log.contains("s5_ok=1"), log)
        XCTAssertTrue(log.contains("xlate_ok=5"), log)
        XCTAssertTrue(log.contains("samplers_ok=5"), log)
        XCTAssertTrue(log.contains("output_ok=5"), log)
        XCTAssertTrue(log.contains("broken_ok=1"), log)
        XCTAssertTrue(log.contains("esp_ok=1"), log)
        XCTAssertTrue(log.contains("log_ok=1"), log)
        XCTAssertTrue(log.contains("version=0xFFFF0200"), log)
    }

    func testD3DXGetShaderSamplersCompiledPS20() {
        // 0.16.3: compiled HLSL ps_2_0 bytecode carries a real CTAB comment;
        // D3DXGetShaderSamplers returns the sampler names from it as pointers
        // into the caller's shader copy and writes the count; the constant
        // table fills GetDesc/GetConstantDesc/defaults and never clobbers
        // its own vtable.
        var buf = [CChar](repeating: 0, count: 4096)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_d3dx_samplers_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("D3DX samplers self-test PASS"), log)
        XCTAssertTrue(log.contains("compile_ok=1"), log)
        XCTAssertTrue(log.contains("tokens_ok=1"), log)
        XCTAssertTrue(log.contains("dcl_ok=1"), log)
        XCTAssertTrue(log.contains("count_ok=1"), log)
        XCTAssertTrue(log.contains("names_ok=1"), log)
        XCTAssertTrue(log.contains("canary_ok=1"), log)
        XCTAssertTrue(log.contains("log_ok=1"), log)
        XCTAssertTrue(log.contains("nulls_ok=1"), log)
        XCTAssertTrue(log.contains("ctab_ok=1"), log)
        XCTAssertTrue(log.contains("table_ok=1"), log)
        XCTAssertTrue(log.contains("desc_ok=1"), log)
        XCTAssertTrue(log.contains("query_ok=1"), log)
        XCTAssertTrue(log.contains("lookup_ok=1"), log)
        XCTAssertTrue(log.contains("index_ok=1"), log)
        XCTAssertTrue(log.contains("constdesc_ok=1"), log)
        XCTAssertTrue(log.contains("defaults_ok=1"), log)
        XCTAssertTrue(log.contains("getconst_ok=1"), log)
        XCTAssertTrue(log.contains("elem_ok=1"), log)
        XCTAssertTrue(log.contains("setdefaults_ok=1"), log)
        XCTAssertTrue(log.contains("release_ok=1"), log)
        XCTAssertTrue(log.contains("esp_ok=1"), log)
    }

    func testD3DXShaderSemanticsAndCTABAfterHeapActivity() {
        // 0.16.4: D3DXGetShaderInputSemantics/OutputSemantics always fill the
        // caller's array even when *pCount still holds the previous sampler
        // count, and sampler/constant names stay valid pointers into their
        // buffers after HeapAlloc activity.
        var buf = [CChar](repeating: 0, count: 4096)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_d3dx_semantics_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("D3DX semantics self-test PASS"), log)
        XCTAssertTrue(log.contains("compile_ok=1"), log)
        XCTAssertTrue(log.contains("tokens_ok=1"), log)
        XCTAssertTrue(log.contains("samplers_ok=1"), log)
        XCTAssertTrue(log.contains("semantics_ok=1"), log)
        XCTAssertTrue(log.contains("nullsem_ok=1"), log)
        XCTAssertTrue(log.contains("outputsem_ok=1"), log)
        XCTAssertTrue(log.contains("log_ok=1"), log)
        XCTAssertTrue(log.contains("heap_ok=1"), log)
        XCTAssertTrue(log.contains("names_after_heap_ok=1"), log)
        XCTAssertTrue(log.contains("table_ok=1"), log)
        XCTAssertTrue(log.contains("ct_names_ok=1"), log)
        XCTAssertTrue(log.contains("ct_defaults_ok=1"), log)
        XCTAssertTrue(log.contains("esp_ok=1"), log)
    }

    func testD3DXCompileShaderMenuVertexShaderVs20() {
        // 0.16.6: the menu vs_2_0 vertex shader (VS_INPUT Position.xy,
        // GbxSampler texcoord math, vs_1_1 and vs_2_0 versions of vsMain)
        // compiles through D3DXCompileShader to vs_2_0 bytecode and the
        // bytecode translates through TMNFShader.c to Metal.
        var buf = [CChar](repeating: 0, count: 2048)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_d3dx_hlsl_vs_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("D3DX hlsl vs self-test PASS"), log)
        XCTAssertTrue(log.contains("compile_ok=1"), log)
        XCTAssertTrue(log.contains("xlate_ok=1"), log)
        XCTAssertTrue(log.contains("dcl_ok=1"), log)
        XCTAssertTrue(log.contains("output_ok=1"), log)
        XCTAssertTrue(log.contains("ctab_ok=1"), log)
        XCTAssertTrue(log.contains("esp_ok=1"), log)
        XCTAssertTrue(log.contains("log_ok=1"), log)
        XCTAssertTrue(log.contains("version=0xFFFE0200"), log)
    }

    func testD3DXCompileShaderVs11ReflectAndFogHelper() {
        // 0.16.14: the generated vs_1_1 shader compiles to vs_1_1 bytecode and
        // HLSL sources calling reflect / GetFogInvIntens compile and translate.
        var buf = [CChar](repeating: 0, count: 2048)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_d3dx_hlsl_extra_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("D3DX hlsl extra self-test PASS"), log)
        XCTAssertTrue(log.contains("vs_ok=1"), log)
        XCTAssertTrue(log.contains("ps_ok=1"), log)
        XCTAssertTrue(log.contains("esp_ok=1"), log)
        XCTAssertTrue(log.contains("xlate_ok=1"), log)
        XCTAssertTrue(log.contains("log_ok=1"), log)
        XCTAssertTrue(log.contains("vs_version=0xFFFE0101"), log)
        XCTAssertTrue(log.contains("ps_version=0xFFFF0200"), log)
    }

    func testD3DXCompileShaderMatrixRegistersAndCTAB() {
        // 0.16.15: a float4x4 HLSL uniform reserves 4 constant registers, the
        // next uniform starts at c4, and mul(matrix, vector) uses all rows.
        var buf = [CChar](repeating: 0, count: 2048)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_d3dx_hlsl_matrix_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("D3DX hlsl matrix self-test PASS"), log)
        XCTAssertTrue(log.contains("compile_ok=1"), log)
        XCTAssertTrue(log.contains("regs_ok=1"), log)
        XCTAssertTrue(log.contains("matrix_ok=1"), log)
        XCTAssertTrue(log.contains("xlate_ok=1"), log)
        XCTAssertTrue(log.contains("log_ok=1"), log)
        XCTAssertTrue(log.contains("esp_ok=1"), log)
        XCTAssertTrue(log.contains("version=0xFFFE0200"), log)
    }

    func testD3DXCompileShaderWrapperStructArrayAndPS14Texld() {
        // 0.16.58: a wrapper whose parameter is named differently from Main
        // compiles (psMain(const PS_INPUT p)), a struct array field gives
        // consecutive TEXCOORD outputs (float2 TcSamples[4] : TEXCOORD0), and
        // ps_1_4 texld takes two operands.
        var buf = [CChar](repeating: 0, count: 2048)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_win32_d3dx_hlsl_wrapper_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("D3DX hlsl wrapper self-test PASS"), log)
        XCTAssertTrue(log.contains("wrapper_ok=1"), log)
        XCTAssertTrue(log.contains("vsarray_ok=1"), log)
        XCTAssertTrue(log.contains("vsoutputs_ok=1"), log)
        XCTAssertTrue(log.contains("ps14_ok=1"), log)
        XCTAssertTrue(log.contains("light_ok=1"), log)
    }
}
