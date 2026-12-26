import XCTest
import Darwin
@testable import TMNFNative

// 0.15.8 follow-up D3DX tests: shader token introspection, matrix math,
// image header parsing (BMP/PNG/JPG/DDS), image decode/encode round trips,
// and the guest-facing texture/surface/shader dispatchers. No network.

final class D3DXRealTests: XCTestCase {
    private func assemble(_ src: String) -> (tokens: [UInt32], count: UInt32)? {
        var tokens = [UInt32](repeating: 0, count: 2048)
        var count: UInt32 = 0
        var log = [CChar](repeating: 0, count: 256)
        let ok = src.withCString { sp in
            tokens.withUnsafeMutableBufferPointer { tp in
                log.withUnsafeMutableBufferPointer { lp in
                    tmnf_d3dx_assemble_shader(sp, UInt32(strlen(sp)), tp.baseAddress, UInt32(tp.count),
                                              &count, lp.baseAddress, lp.count)
                }
            }
        }
        return ok == 1 ? (tokens, count) : nil
    }

    func testShaderTokenIntrospection() {
        let shader = "vs_2_0\ndcl_position v0\ndcl_texcoord v1\ndef c0, 1.0, 2.0, 3.0, 4.0\nmov oPos, v0\nmov oT0, v1\n"
        guard let asm = assemble(shader) else { return XCTFail("assemble failed") }
        XCTAssertEqual(asm.tokens[0], 0xFFFE0200)
        XCTAssertEqual(asm.tokens[Int(asm.count) - 1], 0x0000FFFF)
        var sem = [TmnfD3dxSemantic](repeating: TmnfD3dxSemantic(usage: 0, usage_index: 0), count: 16)
        var count: UInt32 = 16
        let okIn = asm.tokens.withUnsafeBufferPointer { tp in
            sem.withUnsafeMutableBufferPointer { sp in
                tmnf_d3dx_shader_input_semantics(tp.baseAddress, asm.count, sp.baseAddress, &count)
            }
        }
        XCTAssertEqual(okIn, 1)
        XCTAssertEqual(count, 2)
        XCTAssertEqual(sem[0].usage, 0)
        XCTAssertEqual(sem[0].usage_index, 0)
        XCTAssertEqual(sem[1].usage, 5)
        XCTAssertEqual(sem[1].usage_index, 0)
        count = 16
        let okOut = asm.tokens.withUnsafeBufferPointer { tp in
            sem.withUnsafeMutableBufferPointer { sp in
                tmnf_d3dx_shader_output_semantics(tp.baseAddress, asm.count, sp.baseAddress, &count)
            }
        }
        XCTAssertEqual(okOut, 1)
        XCTAssertEqual(count, 2)
        XCTAssertEqual(sem[0].usage, 0)
        XCTAssertEqual(sem[1].usage, 5)
        let cc = asm.tokens.withUnsafeBufferPointer { tp in
            tmnf_d3dx_shader_constant_count(tp.baseAddress, asm.count)
        }
        XCTAssertEqual(cc, 1)

        let ps = "ps_2_0\ndcl_2d s0\ntexld r0, t0, s0\nmov oC0, r0\n"
        guard let psa = assemble(ps) else { return XCTFail("ps assemble failed") }
        var regs = [Int32](repeating: 0, count: 8)
        var n: UInt32 = 8
        let okS = psa.tokens.withUnsafeBufferPointer { tp in
            regs.withUnsafeMutableBufferPointer { rp in
                tmnf_d3dx_shader_samplers(tp.baseAddress, psa.count, rp.baseAddress, &n)
            }
        }
        XCTAssertEqual(okS, 1)
        XCTAssertEqual(n, 1)
        XCTAssertEqual(regs[0], 0)
    }

    func testMatrixAndPlaneMath() {
        var t = [Float](repeating: 0, count: 16)
        tmnf_d3dx_matrix_translation(2.0, 3.5, -1.0, &t)
        XCTAssertEqual(t[0], 1.0)
        XCTAssertEqual(t[5], 1.0)
        XCTAssertEqual(t[10], 1.0)
        XCTAssertEqual(t[15], 1.0)
        XCTAssertEqual(t[12], 2.0)
        XCTAssertEqual(t[13], 3.5)
        XCTAssertEqual(t[14], -1.0)
        var tr = [Float](repeating: 0, count: 16)
        t.withUnsafeBufferPointer { tp in tmnf_d3dx_matrix_transpose(tp.baseAddress, &tr) }
        XCTAssertEqual(tr[3], 2.0)
        XCTAssertEqual(tr[0], 1.0)
        var inv = [Float](repeating: 0, count: 16)
        var det: Float = 0
        let ok = t.withUnsafeBufferPointer { tp in tmnf_d3dx_matrix_inverse(tp.baseAddress, &inv, &det) }
        XCTAssertEqual(ok, 1)
        XCTAssertEqual(det, 1.0, accuracy: 1e-6)
        XCTAssertEqual(inv[12], -2.0, accuracy: 1e-6)
        XCTAssertEqual(inv[13], -3.5, accuracy: 1e-6)
        XCTAssertEqual(inv[14], 1.0, accuracy: 1e-6)
        let singular = [Float](repeating: 0, count: 16)
        var singularOut = [Float](repeating: 0, count: 16)
        var sdet: Float = 1
        let sok = singular.withUnsafeBufferPointer { sp in
            tmnf_d3dx_matrix_inverse(sp.baseAddress, &singularOut, &sdet)
        }
        XCTAssertEqual(sok, 0)
        XCTAssertEqual(sdet, 0.0)

        let plane: [Float] = [1, 0, 0, 0]
        var out = [Float](repeating: 0, count: 4)
        plane.withUnsafeBufferPointer { pp in
            t.withUnsafeBufferPointer { mp in
                tmnf_d3dx_plane_transform(pp.baseAddress, mp.baseAddress, &out)
            }
        }
        XCTAssertEqual(out[0], 1.0)
        XCTAssertEqual(out[1], 0.0)
        XCTAssertEqual(out[2], 0.0)
        XCTAssertEqual(out[3], 0.0)
    }

    private func makeBMP() -> Data {
        var b = [UInt8](repeating: 0, count: 70)
        b[0] = 0x42; b[1] = 0x4D
        b[2] = 70; b[10] = 54; b[14] = 40
        b[18] = 2; b[22] = 2; b[26] = 1; b[28] = 24
        b[34] = 16
        // bottom row: blue, white; top row: red, green (BGR)
        b[54] = 255
        b[57] = 255; b[58] = 255; b[59] = 255
        b[64] = 255
        b[66] = 255
        return Data(b)
    }

    func testImageInfoAndDecodeBMP() {
        let d = makeBMP()
        var info = TmnfD3dxImageInfo(width: 0, height: 0, depth: 0, mip_levels: 0,
                                     format: 0, resource_type: 0, file_format: 0)
        let ok = d.withUnsafeBytes { bp in
            tmnf_d3dx_get_image_info(bp.baseAddress, UInt32(d.count), &info)
        }
        XCTAssertEqual(ok, 1)
        XCTAssertEqual(info.width, 2)
        XCTAssertEqual(info.height, 2)
        XCTAssertEqual(info.file_format, 0)
        var rgba: UnsafeMutablePointer<UInt8>? = nil
        var w: UInt32 = 0, h: UInt32 = 0
        let dec = d.withUnsafeBytes { bp in
            tmnf_d3dx_decode_image(bp.baseAddress, UInt32(d.count), &rgba, &w, &h)
        }
        XCTAssertEqual(dec, 1)
        XCTAssertEqual(w, 2); XCTAssertEqual(h, 2)
        if let p = rgba {
            XCTAssertEqual(p[0], 255); XCTAssertEqual(p[1], 0); XCTAssertEqual(p[2], 0) // red
            XCTAssertEqual(p[4], 0); XCTAssertEqual(p[5], 255); XCTAssertEqual(p[6], 0) // green
            XCTAssertEqual(p[8], 0); XCTAssertEqual(p[9], 0); XCTAssertEqual(p[10], 255) // blue
            free(p)
        }
    }

    func testImageInfoPNGJPGDDS() {
        let rgba: [UInt8] = [255,0,0,255, 0,255,0,255, 0,0,255,255, 255,255,255,255]
        var png: UnsafeMutablePointer<UInt8>? = nil
        var pngSize: UInt32 = 0
        let enc = rgba.withUnsafeBufferPointer { rp in
            tmnf_d3dx_encode_image(rp.baseAddress, 2, 2, 2, &png, &pngSize)
        }
        XCTAssertEqual(enc, 1)
        if let pp = png {
            var info = TmnfD3dxImageInfo(width: 0, height: 0, depth: 0, mip_levels: 0,
                                         format: 0, resource_type: 0, file_format: 0)
            let ok = tmnf_d3dx_get_image_info(pp, pngSize, &info)
            XCTAssertEqual(ok, 1)
            XCTAssertEqual(info.width, 2); XCTAssertEqual(info.height, 2)
            XCTAssertEqual(info.file_format, 2)
            var dec: UnsafeMutablePointer<UInt8>? = nil
            var w: UInt32 = 0, h: UInt32 = 0
            XCTAssertEqual(tmnf_d3dx_decode_image(pp, pngSize, &dec, &w, &h), 1)
            XCTAssertEqual(w, 2); XCTAssertEqual(h, 2)
            if let dp = dec {
                XCTAssertEqual(dp[0], 255); XCTAssertEqual(dp[4 + 1], 255)
                free(dp)
            }
            free(pp)
        }
        // PNG header only (IHDR) -> 3x2
        let pngHeader: [UInt8] = [0x89,0x50,0x4E,0x47,0x0D,0x0A,0x1A,0x0A,
                                  0,0,0,13,0x49,0x48,0x44,0x52,
                                  0,0,0,3, 0,0,0,2, 8,6,0,0,0, 0,0,0,0]
        var pi = TmnfD3dxImageInfo(width: 0, height: 0, depth: 0, mip_levels: 0,
                                   format: 0, resource_type: 0, file_format: 0)
        let pok = pngHeader.withUnsafeBytes { bp in
            tmnf_d3dx_get_image_info(bp.baseAddress, UInt32(pngHeader.count), &pi)
        }
        XCTAssertEqual(pok, 1)
        XCTAssertEqual(pi.width, 3); XCTAssertEqual(pi.height, 2); XCTAssertEqual(pi.file_format, 2)

        // Minimal baseline JPEG SOF0 header: 3x2
        let jpgHeader: [UInt8] = [0xFF,0xD8, 0xFF,0xC0, 0x00,0x11, 0x08, 0x00,0x02, 0x00,0x03,
                                  0x03, 0x01,0x22,0x00, 0x02,0x11,0x01, 0x03,0x11,0x01, 0xFF,0xD9]
        var ji = TmnfD3dxImageInfo(width: 0, height: 0, depth: 0, mip_levels: 0,
                                   format: 0, resource_type: 0, file_format: 0)
        let jok = jpgHeader.withUnsafeBytes { bp in
            tmnf_d3dx_get_image_info(bp.baseAddress, UInt32(jpgHeader.count), &ji)
        }
        XCTAssertEqual(jok, 1)
        XCTAssertEqual(ji.width, 3); XCTAssertEqual(ji.height, 2); XCTAssertEqual(ji.file_format, 1)

        // DDS DXT1 4x4
        var dds = [UInt8](repeating: 0, count: 144)
        dds[0] = 0x44; dds[1] = 0x44; dds[2] = 0x53; dds[3] = 0x20
        dds[4] = 124
        dds[12] = 4; dds[16] = 4; dds[28] = 1
        dds[76] = 32; dds[80] = 4
        dds[84] = 0x44; dds[85] = 0x58; dds[86] = 0x54; dds[87] = 0x31
        dds[128] = 0x00; dds[129] = 0xF8; dds[130] = 0x1F; dds[131] = 0x00
        var di = TmnfD3dxImageInfo(width: 0, height: 0, depth: 0, mip_levels: 0,
                                   format: 0, resource_type: 0, file_format: 0)
        let dok = dds.withUnsafeBytes { bp in
            tmnf_d3dx_get_image_info(bp.baseAddress, UInt32(dds.count), &di)
        }
        XCTAssertEqual(dok, 1)
        XCTAssertEqual(di.width, 4); XCTAssertEqual(di.height, 4)
        XCTAssertEqual(di.file_format, 3)
        XCTAssertEqual(di.format, 0x31545844)
        var dec: UnsafeMutablePointer<UInt8>? = nil
        var w: UInt32 = 0, h: UInt32 = 0
        XCTAssertEqual(dds.withUnsafeBytes { bp in
            tmnf_d3dx_decode_image(bp.baseAddress, UInt32(dds.count), &dec, &w, &h)
        }, 1)
        XCTAssertEqual(w, 4); XCTAssertEqual(h, 4)
        if let dp = dec {
            XCTAssertEqual(dp[0], 255); XCTAssertEqual(dp[1], 0); XCTAssertEqual(dp[2], 0)
            free(dp)
        }
    }

    func testTgaDecodeInfoAndPixels() {
        // 2x2 32-bit uncompressed TGA, bottom-left origin (descriptor 0x08).
        var tga = [UInt8](repeating: 0, count: 18 + 16)
        tga[2] = 2 // true-color
        tga[7] = 0
        tga[12] = 2; tga[14] = 2
        tga[16] = 32; tga[17] = 0x08
        // File order: bottom row (blue, red), top row (green, white).
        let bgra: [(UInt8, UInt8, UInt8, UInt8)] = [
            (255, 0, 0, 255), (0, 0, 255, 128),
            (0, 255, 0, 255), (255, 255, 255, 255),
        ]
        for (i, p) in bgra.enumerated() {
            let o = 18 + i * 4
            tga[o] = p.0; tga[o + 1] = p.1; tga[o + 2] = p.2; tga[o + 3] = p.3
        }
        var info = TmnfD3dxImageInfo(width: 0, height: 0, depth: 0, mip_levels: 0,
                                     format: 0, resource_type: 0, file_format: 0)
        let ok = tga.withUnsafeBytes { bp in
            tmnf_d3dx_get_image_info(bp.baseAddress, UInt32(tga.count), &info)
        }
        XCTAssertEqual(ok, 1)
        XCTAssertEqual(info.width, 2); XCTAssertEqual(info.height, 2)
        XCTAssertEqual(info.file_format, 6)
        var dec: UnsafeMutablePointer<UInt8>? = nil
        var w: UInt32 = 0, h: UInt32 = 0
        XCTAssertEqual(tga.withUnsafeBytes { bp in
            tmnf_d3dx_decode_image(bp.baseAddress, UInt32(tga.count), &dec, &w, &h)
        }, 1)
        XCTAssertEqual(w, 2); XCTAssertEqual(h, 2)
        if let dp = dec {
            // Top-left is green, top-right white, bottom-left blue, bottom-right red.
            XCTAssertEqual(dp[0], 0); XCTAssertEqual(dp[1], 255); XCTAssertEqual(dp[2], 0); XCTAssertEqual(dp[3], 255)
            XCTAssertEqual(dp[4], 255); XCTAssertEqual(dp[5], 255); XCTAssertEqual(dp[6], 255); XCTAssertEqual(dp[7], 255)
            XCTAssertEqual(dp[8], 0); XCTAssertEqual(dp[9], 0); XCTAssertEqual(dp[10], 255); XCTAssertEqual(dp[11], 255)
            XCTAssertEqual(dp[12], 255); XCTAssertEqual(dp[13], 0); XCTAssertEqual(dp[14], 0); XCTAssertEqual(dp[15], 128)
            free(dp)
        }

        // 2x2 RLE TGA (image_type 10), top-left origin: one run of 2 white, then 2 raw (red, green).
        var rle: [UInt8] = [0, 0, 10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 2, 0, 24, 0x20]
        rle += [0x81, 255, 255, 255]
        rle += [0x01, 0, 0, 255, 0, 255, 0]
        var rdec: UnsafeMutablePointer<UInt8>? = nil
        var rw: UInt32 = 0, rh: UInt32 = 0
        XCTAssertEqual(rle.withUnsafeBytes { bp in
            tmnf_d3dx_decode_image(bp.baseAddress, UInt32(rle.count), &rdec, &rw, &rh)
        }, 1)
        XCTAssertEqual(rw, 2); XCTAssertEqual(rh, 2)
        if let dp = rdec {
            XCTAssertEqual(dp[0], 255); XCTAssertEqual(dp[1], 255); XCTAssertEqual(dp[2], 255)
            XCTAssertEqual(dp[4], 255); XCTAssertEqual(dp[5], 255); XCTAssertEqual(dp[6], 255)
            XCTAssertEqual(dp[8], 255); XCTAssertEqual(dp[9], 0); XCTAssertEqual(dp[10], 0)
            XCTAssertEqual(dp[12], 0); XCTAssertEqual(dp[13], 255); XCTAssertEqual(dp[14], 0)
            free(dp)
        }
    }

    func testImageEncodeRoundTrips() {
        let rgba: [UInt8] = [255,0,0,255, 0,255,0,255, 0,0,255,255, 255,255,255,255]
        for fmt: (UInt32, UInt32) in [(0, 0), (2, 2), (3, 3)] {
            var out: UnsafeMutablePointer<UInt8>? = nil
            var outSize: UInt32 = 0
            XCTAssertEqual(rgba.withUnsafeBufferPointer { rp in
                tmnf_d3dx_encode_image(rp.baseAddress, 2, 2, fmt.0, &out, &outSize)
            }, 1)
            guard let data = out else { return XCTFail("encode failed") }
            var info = TmnfD3dxImageInfo(width: 0, height: 0, depth: 0, mip_levels: 0,
                                         format: 0, resource_type: 0, file_format: 0)
            XCTAssertEqual(tmnf_d3dx_get_image_info(data, outSize, &info), 1)
            XCTAssertEqual(info.file_format, fmt.1)
            XCTAssertEqual(info.width, 2); XCTAssertEqual(info.height, 2)
            var dec: UnsafeMutablePointer<UInt8>? = nil
            var w: UInt32 = 0, h: UInt32 = 0
            XCTAssertEqual(tmnf_d3dx_decode_image(data, outSize, &dec, &w, &h), 1)
            XCTAssertEqual(w, 2); XCTAssertEqual(h, 2)
            if let dp = dec {
                for i in 0..<16 { XCTAssertEqual(dp[i], rgba[i]) }
                free(dp)
            }
            free(data)
        }
    }

    func testGuestShaderSelfTest() {
        var log = [CChar](repeating: 0, count: 2048)
        let ok = log.withUnsafeMutableBufferPointer { lp in
            tmnf_d3dx_self_test_guest(lp.baseAddress, lp.count)
        }
        let text = String(cString: log)
        XCTAssertEqual(ok, 1, text)
        XCTAssertTrue(text.contains("D3DX guest self-test PASS"), text)
        XCTAssertTrue(text.contains("inputs=2[0,0][5,0]"), text)
        XCTAssertTrue(text.contains("samplers=1"), text)
    }

    func testTextureFromMemorySelfTest() {
        var log = [CChar](repeating: 0, count: 2048)
        let ok = log.withUnsafeMutableBufferPointer { lp in
            tmnf_d3dx_self_test_texture(lp.baseAddress, lp.count)
        }
        let text = String(cString: log)
        XCTAssertEqual(ok, 1, text)
        XCTAssertTrue(text.contains("D3DX texture self-test PASS"), text)
        XCTAssertTrue(text.contains("info=2x2 filefmt=0"), text)
        XCTAssertTrue(text.contains("pixels=1"), text)
        XCTAssertTrue(text.contains("default_ok=1"), text)
        XCTAssertTrue(text.contains("srcinfo_ok=1"), text)
    }

    func testSurfaceLoadSaveSelfTest() {
        var log = [CChar](repeating: 0, count: 2048)
        let ok = log.withUnsafeMutableBufferPointer { lp in
            tmnf_d3dx_self_test_surface(lp.baseAddress, lp.count)
        }
        let text = String(cString: log)
        XCTAssertEqual(ok, 1, text)
        XCTAssertTrue(text.contains("D3DX surface self-test PASS"), text)
        XCTAssertTrue(text.contains("mem=1"), text)
        XCTAssertTrue(text.contains("save=1"), text)
        XCTAssertTrue(text.contains("fromSurface=1"), text)
        XCTAssertTrue(text.contains("fromFileMemory=1"), text)
        XCTAssertTrue(text.contains("bmpinfo=1"), text)
        XCTAssertTrue(text.contains("jpgmem=1"), text)
    }

    func testSurfaceLoadIntoCompressedTextureFormats() {
        // 0.16.11: a D3DX surface load into a compressed texture stores an
        // RGBA override (no raw write overflow into the next texture), honors
        // the source rect offset and ColorKey, and DXT4 decodes as DXT5.
        var log = [CChar](repeating: 0, count: 2048)
        let ok = log.withUnsafeMutableBufferPointer { lp in
            tmnf_d3dx_self_test_surface_formats(lp.baseAddress, lp.count)
        }
        let text = String(cString: log)
        XCTAssertEqual(ok, 1, text)
        XCTAssertTrue(text.contains("D3DX surface formats self-test PASS"), text)
        XCTAssertTrue(text.contains("dxt5_ok=1"), text)
        XCTAssertTrue(text.contains("guard_ok=1"), text)
        XCTAssertTrue(text.contains("colorkey_ok=1"), text)
        XCTAssertTrue(text.contains("dxt4_ok=1"), text)
    }
}
