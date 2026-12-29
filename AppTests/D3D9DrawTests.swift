import XCTest
@testable import TMNFNative

final class D3D9DrawTests: XCTestCase {
    func testSyntheticTexturedDrawMatchesMetalPixels() {
        var buf = [CChar](repeating: 0, count: 1024)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_d3d9_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("D3D9 synthetic draw PASS"), log)
        XCTAssertTrue(log.contains("centre(32,32)=(0,255,0,255)"), log)
        XCTAssertTrue(log.contains("tri(6,32)=(255,0,0,255)"), log)
        XCTAssertTrue(log.contains("bg(56,56)=(0,0,255,255)"), log)
        // 0.15.6: slot 49 (SetMaterial) and slot 50 (GetMaterial) are real
        // calls now, not missing-slot defaults.
        XCTAssertTrue(log.contains("vtable=ok"), log)
        XCTAssertTrue(log.contains("material=ok"), log)
    }

    func testSyntheticDrawStillPassesAfterTheHeapWasSpent() {
        // The game's startup run can spend the guest heap on mapped files and
        // D3D9 surfaces (0.15.1 left draws=0, cap_w=0). The self-test rewinds
        // the heap inside its own temp memory and restores the cursor after.
        let marker = tmnf_win32_heap_mark()
        defer { tmnf_win32_heap_rewind(marker) }
        let big = tmnf_win32_heap_alloc(20 * 1024 * 1024, 1)
        XCTAssertNotEqual(big, 0)
        let spent = tmnf_win32_heap_mark()
        XCTAssertGreaterThan(spent, marker)

        var buf = [CChar](repeating: 0, count: 1024)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_d3d9_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("D3D9 synthetic draw PASS"), log)
        // The self-test must not move the app's guest heap cursor.
        XCTAssertEqual(tmnf_win32_heap_mark(), spent)
    }

    func testDeviceDispatchPopsArgsAndCreateQuerySetsOutPointer() {
        // 0.15.9 (freemilk 10): CreateQuery (slot 118) takes two arguments,
        // sets *ppQuery and keeps the stack balanced; the query pool does
        // not run dry after 16 queries and Release frees slots. Other
        // device slots fixed in the same step pop exact args and write
        // their out pointers.
        var buf = [CChar](repeating: 0, count: 2048)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_d3d9_device_dispatch_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("D3D9 device dispatch self-test PASS"), log)
        XCTAssertTrue(log.contains("query_ok=1"), log)
        XCTAssertTrue(log.contains("pool_ok=1"), log)
        XCTAssertTrue(log.contains("fail_hr=0x8007000E"), log)
        XCTAssertTrue(log.contains("fail_null=1"), log)
        XCTAssertTrue(log.contains("release_ok=1"), log)
        XCTAssertTrue(log.contains("reuse_ok=1"), log)
        XCTAssertTrue(log.contains("simple_ok=1"), log)
        XCTAssertTrue(log.contains("outs_ok=1"), log)
        XCTAssertTrue(log.contains("creates_ok=1"), log)
    }

    func testPresentLogLineHasElapsedMilliseconds() {
        // 0.16.6: the D3D9 Present log line carries elapsed_ms so the next
        // phone log shows the real time to the menu.
        var capBuf = [CChar](repeating: 0, count: 32768)
        var ok: Int32 = 0
        var runLog = ""
        var captured = ""
        capBuf.withUnsafeMutableBufferPointer { logPtr in
            tmnf_win32_set_log(logPtr.baseAddress, logPtr.count)
            var buf = [CChar](repeating: 0, count: 1024)
            ok = buf.withUnsafeMutableBufferPointer { ptr in
                tmnf_d3d9_self_test(ptr.baseAddress, ptr.count)
            }
            runLog = String(cString: buf)
            captured = String(cString: logPtr.baseAddress!)
            tmnf_win32_set_log(nil, 0)
        }
        XCTAssertEqual(ok, 1, runLog)
        XCTAssertTrue(captured.contains("D3D9 Present #1 -> Metal:"), captured)
        XCTAssertTrue(captured.contains("elapsed_ms="), captured)
    }

    func testShaderDrawWithVs20UsesShaderPathNotFixedFunction() {
        // 0.16.7: a draw with a vs_2_0 vertex shader runs through the Metal
        // shader pipeline (not the fixed-function vertex transform) and no
        // longer logs the ShaderPipeline::slot_0 placeholder.
        var capBuf = [CChar](repeating: 0, count: 32768)
        var ok: Int32 = 0
        var runLog = ""
        var captured = ""
        capBuf.withUnsafeMutableBufferPointer { logPtr in
            tmnf_win32_set_log(logPtr.baseAddress, logPtr.count)
            var buf = [CChar](repeating: 0, count: 2048)
            ok = buf.withUnsafeMutableBufferPointer { ptr in
                tmnf_d3d9_shader_self_test(ptr.baseAddress, ptr.count)
            }
            runLog = String(cString: buf)
            captured = String(cString: logPtr.baseAddress!)
            tmnf_win32_set_log(nil, 0)
        }
        XCTAssertEqual(ok, 1, runLog)
        XCTAssertTrue(runLog.contains("D3D9 vs_2_0 shader self-test PASS"), runLog)
        XCTAssertTrue(runLog.contains("shader_ok=1"), runLog)
        XCTAssertTrue(runLog.contains("draw_ok=1"), runLog)
        XCTAssertTrue(runLog.contains("shader_path=1"), runLog)
        XCTAssertTrue(runLog.contains("fixed_fallback=0"), runLog)
        XCTAssertTrue(runLog.contains("pixel_ok=1"), runLog)
        XCTAssertTrue(runLog.contains("center=(255,0,0,255)"), runLog)
        XCTAssertTrue(captured.contains("D3D9 shader draw (vs=0x"), captured)
        XCTAssertTrue(captured.contains("Metal vertex shader pipeline"), captured)
        XCTAssertFalse(captured.contains("fixed-function vertex layout and texture path used"), captured)
        XCTAssertFalse(captured.contains("ShaderPipeline::slot_0"), captured)
    }

    func testMenuVs20ShaderDrawsThroughMetal() {
        // 0.16.7: the menu vs_2_0 HLSL shader (GbxSampler vertex texture
        // lookup, Position -> oPos, TexCoord offset -> oT0) compiles, runs
        // through the Metal shader pipeline and samples the stage-257
        // vertex texture to produce the expected green center pixel.
        var capBuf = [CChar](repeating: 0, count: 32768)
        var ok: Int32 = 0
        var runLog = ""
        var captured = ""
        capBuf.withUnsafeMutableBufferPointer { logPtr in
            tmnf_win32_set_log(logPtr.baseAddress, logPtr.count)
            var buf = [CChar](repeating: 0, count: 2048)
            ok = buf.withUnsafeMutableBufferPointer { ptr in
                tmnf_d3d9_menu_shader_self_test(ptr.baseAddress, ptr.count)
            }
            runLog = String(cString: buf)
            captured = String(cString: logPtr.baseAddress!)
            tmnf_win32_set_log(nil, 0)
        }
        XCTAssertEqual(ok, 1, runLog)
        XCTAssertTrue(runLog.contains("D3D9 menu shader self-test PASS"), runLog)
        XCTAssertTrue(runLog.contains("hlsl_ok=1"), runLog)
        XCTAssertTrue(runLog.contains("shader_ok=1"), runLog)
        XCTAssertTrue(runLog.contains("draw_ok=1"), runLog)
        XCTAssertTrue(runLog.contains("pixel_ok=1"), runLog)
        XCTAssertTrue(runLog.contains("center=(0,255,0,255)"), runLog)
        XCTAssertTrue(captured.contains("D3D9 shader draw (vs=0x"), captured)
        XCTAssertTrue(captured.contains("Metal vertex shader pipeline"), captured)
        XCTAssertFalse(captured.contains("ShaderPipeline::slot_0"), captured)
    }

    func testBackgroundShaderUsesStageTextureAndIgnoresTci() {
        // 0.16.18: a fullscreen quad drawn by the menu's background vs_2_0 HLSL
        // shader (TexCoord0 computed from the clip-space position with texture
        // and render size constants) samples stage 0 at the vertex shader's
        // oT0 even when D3DTSS_TEXCOORDINDEX says 1.
        var buf = [CChar](repeating: 0, count: 2048)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_d3d9_background_shader_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("D3D9 background shader self-test PASS"), log)
        XCTAssertTrue(log.contains("hlsl_ok=1"), log)
        XCTAssertTrue(log.contains("shader_ok=1"), log)
        XCTAssertTrue(log.contains("draw_ok=1"), log)
        XCTAssertTrue(log.contains("tci_ok=1"), log)
        XCTAssertTrue(log.contains("left_ok=1"), log)
        XCTAssertTrue(log.contains("right_ok=1"), log)
    }

    func testStateBlockCaptureApplyRestoresDeviceState() {
        // 0.16.20: the menu saves the 3D scene state with CreateStateBlock /
        // Capture and restores it after the UI pass with Apply; a recorded
        // Begin/EndStateBlock applies the fields changed while recording, and
        // a PIXELSTATE block restores pixel state without the viewport.
        var buf = [CChar](repeating: 0, count: 2048)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_d3d9_stateblock_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("D3D9 state block self-test PASS"), log)
        XCTAssertTrue(log.contains("setup_ok=1"), log)
        XCTAssertTrue(log.contains("capture_api_ok=1"), log)
        XCTAssertTrue(log.contains("capture_draw_ok=1"), log)
        XCTAssertTrue(log.contains("record_api_ok=1"), log)
        XCTAssertTrue(log.contains("record_draw_ok=1"), log)
        XCTAssertTrue(log.contains("pixel_ok=1"), log)
        XCTAssertTrue(log.contains("reuse_ok=1"), log)
    }

    func testFixedPixelStageBindsTexturesSamplersAndAlphaTest() {
        // 0.16.8: the fixed-function pixel stage evaluates D3D9 texture stage
        // states over multiple stages, binds each stage's texture and sampler
        // state, and discards fragments failing the alpha test.
        var buf = [CChar](repeating: 0, count: 2048)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_d3d9_fixed_pixel_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("D3D9 fixed pixel self-test PASS"), log)
        XCTAssertTrue(log.contains("setup_ok=1"), log)
        XCTAssertTrue(log.contains("tss_ok=1"), log)
        XCTAssertTrue(log.contains("point_ok=1"), log)
        XCTAssertTrue(log.contains("linear_ok=1"), log)
        XCTAssertTrue(log.contains("alpha_ok=1"), log)
        XCTAssertTrue(log.contains("stage0_ok=1"), log)
        XCTAssertTrue(log.contains("fog_ok=1"), log)
    }

    func testPixelShaderStageSamplesTexcoordSetOneFogAndAlphaTest() {
        // 0.16.10: translated pixel shader draws decode format 32 in RGBA byte
        // order, map texcoord set 1, apply D3D9 fog and inject the alpha test.
        var buf = [CChar](repeating: 0, count: 2048)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_d3d9_pixel_shader_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("D3D9 pixel shader self-test PASS"), log)
        XCTAssertTrue(log.contains("setup_ok=1"), log)
        XCTAssertTrue(log.contains("uv1_ok=1"), log)
        XCTAssertTrue(log.contains("fog_ok=1"), log)
        XCTAssertTrue(log.contains("discard_ok=1"), log)
        XCTAssertTrue(log.contains("alpha_pass_ok=1"), log)
        XCTAssertTrue(log.contains("hybrid_ok=1"), log)
        XCTAssertTrue(log.contains("hybrid_path_ok=1"), log)
    }

    func testShaderTranslationMapsPixelStageRules() {
        // 0.16.10: the SM2 translator maps texcoord sets, colour/fog outputs,
        // sampler declarations, fog uniform and alpha test injection.
        var buf = [CChar](repeating: 0, count: 2048)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_d3d9_shader_translation_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("D3D9 shader translation self-test PASS"), log)
        XCTAssertTrue(log.contains("ps_ok=1"), log)
        XCTAssertTrue(log.contains("vs_ok=1"), log)
        XCTAssertTrue(log.contains("sampler_ok=1"), log)
        XCTAssertTrue(log.contains("fog_uniform_ok=1"), log)
        XCTAssertTrue(log.contains("alpha_test_ok=1"), log)
        XCTAssertTrue(log.contains("uv1_ok=1"), log)
        XCTAssertTrue(log.contains("ops_ok=1"), log)
        XCTAssertTrue(log.contains("input_mask_ok=1"), log)
        XCTAssertTrue(log.contains("cube_ok=1"), log)
    }

    func testTexturePoolReclaimsReleasedTextures() {
        var buf = [CChar](repeating: 0, count: 2048)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_d3d9_texture_pool_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("D3D9 texture pool self-test PASS"), log)
        XCTAssertTrue(log.contains("create1_ok=1"), log)
        XCTAssertTrue(log.contains("sweep_ok=1"), log)
        XCTAssertTrue(log.contains("create2_ok=1"), log)
    }

    func testVertexBufferPoolReclaimsReleasedBuffersInSameFrame() {
        // 0.16.41: the menu keeps one vertex buffer per static geometry record
        // and builds the next screen before the old one is released; a Released
        // buffer is reclaimed by the next CreateVertexBuffer in the same frame
        // (the game retries before Present), and a full pool reports failure
        // with a null out pointer.
        var buf = [CChar](repeating: 0, count: 2048)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_d3d9_buffer_pool_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("D3D9 buffer pool self-test PASS"), log)
        XCTAssertTrue(log.contains("create_ok=1"), log)
        XCTAssertTrue(log.contains("full_ok=1"), log)
        XCTAssertTrue(log.contains("reclaim_ok=1"), log)
        XCTAssertTrue(log.contains("present_ok=1"), log)
    }

    func testDrawUsesGameSetStage0TextureForBackgroundAndFont() {
        // 0.16.11: the background draw samples the background texture loaded
        // through D3DX into a DXT5 texture (not the font atlas), the font draw
        // samples the font atlas, and the fixed-function pixel stage follows
        // the stage-0 texture state. The draw-state change log names the
        // texture the game set and the one the draw used.
        var capBuf = [CChar](repeating: 0, count: 65536)
        var ok: Int32 = 0
        var runLog = ""
        var captured = ""
        capBuf.withUnsafeMutableBufferPointer { logPtr in
            tmnf_win32_set_log(logPtr.baseAddress, logPtr.count)
            var buf = [CChar](repeating: 0, count: 2048)
            ok = buf.withUnsafeMutableBufferPointer { ptr in
                tmnf_d3d9_draw_texture_self_test(ptr.baseAddress, ptr.count)
            }
            runLog = String(cString: buf)
            captured = String(cString: logPtr.baseAddress!)
            tmnf_win32_set_log(nil, 0)
        }
        XCTAssertEqual(ok, 1, runLog)
        XCTAssertTrue(runLog.contains("D3D9 draw texture self-test PASS"), runLog)
        XCTAssertTrue(runLog.contains("setup_ok=1"), runLog)
        XCTAssertTrue(runLog.contains("bg_ok=1"), runLog)
        XCTAssertTrue(runLog.contains("font_ok=1"), runLog)
        XCTAssertTrue(runLog.contains("tss_ok=1"), runLog)
        XCTAssertTrue(runLog.contains("name_ok=1"), runLog)
        XCTAssertTrue(runLog.contains("log_ok=1"), runLog)
        XCTAssertTrue(captured.contains("D3D9 draw state change"), captured)
        XCTAssertTrue(captured.contains("game_set="), captured)
        XCTAssertTrue(captured.contains("draw_used="), captured)
        XCTAssertTrue(captured.contains("BackgroundLocalDayTime.tga"), captured)
        XCTAssertTrue(captured.contains("United_00.dds"), captured)
        XCTAssertTrue(captured.contains("D3D9 SetTexture stage=0"), captured)
    }

    func testCapsAndAllBoundTextureStagesAreApplied() {
        // Both adapter and device must report the Metal combiner limits,
        // and the fixed pixel stage applies all bound texture stages even when
        // only stage 0 has explicit TSS. Also checks the TSS and per-draw logs.
        var capBuf = [CChar](repeating: 0, count: 65536)
        var ok: Int32 = 0
        var runLog = ""
        var captured = ""
        capBuf.withUnsafeMutableBufferPointer { logPtr in
            tmnf_win32_set_log(logPtr.baseAddress, logPtr.count)
            var buf = [CChar](repeating: 0, count: 2048)
            ok = buf.withUnsafeMutableBufferPointer { ptr in
                tmnf_d3d9_multistage_self_test(ptr.baseAddress, ptr.count)
            }
            runLog = String(cString: buf)
            captured = String(cString: logPtr.baseAddress!)
            tmnf_win32_set_log(nil, 0)
        }
        XCTAssertEqual(ok, 1, runLog)
        XCTAssertTrue(runLog.contains("D3D9 multistage self-test PASS"), runLog)
        XCTAssertTrue(runLog.contains("setup_ok=1"), runLog)
        XCTAssertTrue(runLog.contains("caps_ok=1"), runLog)
        XCTAssertTrue(runLog.contains("stage_count_ok=1"), runLog)
        XCTAssertTrue(runLog.contains("pixel_ok=1"), runLog)
        XCTAssertTrue(captured.contains("D3D9 SetTextureStageState stage=0"), captured)
        XCTAssertTrue(captured.contains("D3D9 draw #"), captured)
        XCTAssertTrue(captured.contains("stages=3"), captured)
    }

    func testTextureMipLevelsKeepSeparateStorageAndLevelZeroSampling() {
        // 0.16.14: each mip level has its own buffer and pitch. Writing the
        // smaller levels must not overwrite level 0, and the draw samples red
        // level 0 even though levels 1 and 2 were filled green and blue.
        var buf = [CChar](repeating: 0, count: 2048)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_d3d9_texture_levels_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("D3D9 texture levels self-test PASS"), log)
        XCTAssertTrue(log.contains("setup_ok=1"), log)
        XCTAssertTrue(log.contains("count_ok=1"), log)
        XCTAssertTrue(log.contains("ptrs_ok=1"), log)
        XCTAssertTrue(log.contains("pitches_ok=1"), log)
        XCTAssertTrue(log.contains("desc_ok=1"), log)
        XCTAssertTrue(log.contains("surface_ok=1"), log)
        XCTAssertTrue(log.contains("pixel_ok=1"), log)
        XCTAssertTrue(log.contains("center=(255,0,0,255)"), log)
    }

    func testFixedFunctionTexGenAndTextureMatrix() {
        // 0.16.15: camera-space normal / reflection texture coordinate
        // generation, a COUNT2 texture transform matrix and a normal read from
        // vertex stream 1 feed the fixed-function pixel stage.
        var buf = [CChar](repeating: 0, count: 2048)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_d3d9_texgen_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("D3D9 texgen self-test PASS"), log)
        XCTAssertTrue(log.contains("setup_ok=1"), log)
        XCTAssertTrue(log.contains("stream_ok=1"), log)
        XCTAssertTrue(log.contains("normal_ok=1"), log)
        XCTAssertTrue(log.contains("reflection_ok=1"), log)
        XCTAssertTrue(log.contains("normal=(255,255,255,255)"), log)
        XCTAssertTrue(log.contains("refl=(255,0,0,255)"), log)
    }

    func testMidFrameClearSplitsPassAndKeepsDraws() {
        // 0.16.16: a Clear in the middle of a frame clears the render target
        // without discarding draws already collected. The earlier red draw must
        // stay at the center and the later blue draw must pass the cleared
        // depth test in the upper right.
        var capBuf = [CChar](repeating: 0, count: 65536)
        var ok: Int32 = 0
        var runLog = ""
        var captured = ""
        capBuf.withUnsafeMutableBufferPointer { logPtr in
            tmnf_win32_set_log(logPtr.baseAddress, logPtr.count)
            var buf = [CChar](repeating: 0, count: 2048)
            ok = buf.withUnsafeMutableBufferPointer { ptr in
                tmnf_d3d9_midframe_clear_self_test(ptr.baseAddress, ptr.count)
            }
            runLog = String(cString: buf)
            captured = String(cString: logPtr.baseAddress!)
            tmnf_win32_set_log(nil, 0)
        }
        XCTAssertEqual(ok, 1, runLog)
        XCTAssertTrue(runLog.contains("D3D9 midframe clear self-test PASS"), runLog)
        XCTAssertTrue(runLog.contains("setup_ok=1"), runLog)
        XCTAssertTrue(runLog.contains("kept_ok=1"), runLog)
        XCTAssertTrue(runLog.contains("depth_ok=1"), runLog)
        XCTAssertTrue(runLog.contains("center=(255,0,0,255)"), runLog)
        XCTAssertTrue(runLog.contains("corner=(0,0,255,255)"), runLog)
        XCTAssertTrue(captured.contains("D3D9 Clear(flags=0x2"), captured)
    }
}
