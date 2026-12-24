import XCTest
@testable import TMNFNative

final class ZProbeTests: XCTestCase {
    func testProbe() {
        let audio = AudioSelfTestRunner.run()
        print("PROBE_AUDIO passed=\(audio.passed) engine=\(audio.engineRunning) summary=\(audio.summary)")
        for line in audio.logLines.suffix(20) { print("PROBE_AUDIO_LOG \(line)") }

        var buf1 = [CChar](repeating: 0, count: 2048)
        var cap1 = [CChar](repeating: 0, count: 32768)
        var ok1: Int32 = 0
        var res1 = ""
        var log1 = ""
        cap1.withUnsafeMutableBufferPointer { lp in
            tmnf_win32_set_log(lp.baseAddress, lp.count)
            ok1 = buf1.withUnsafeMutableBufferPointer { p in
                tmnf_d3d9_shader_self_test(p.baseAddress, p.count)
            }
            res1 = String(cString: buf1)
            log1 = String(cString: lp.baseAddress!)
            tmnf_win32_set_log(nil, 0)
        }
        print("PROBE_SIMPLE ok=\(ok1) res=\(res1)")
        print("PROBE_SIMPLE_LOG \(log1)")

        var buf2 = [CChar](repeating: 0, count: 2048)
        var cap2 = [CChar](repeating: 0, count: 32768)
        var ok2: Int32 = 0
        var res2 = ""
        var log2 = ""
        cap2.withUnsafeMutableBufferPointer { lp in
            tmnf_win32_set_log(lp.baseAddress, lp.count)
            ok2 = buf2.withUnsafeMutableBufferPointer { p in
                tmnf_d3d9_menu_shader_self_test(p.baseAddress, p.count)
            }
            res2 = String(cString: buf2)
            log2 = String(cString: lp.baseAddress!)
            tmnf_win32_set_log(nil, 0)
        }
        print("PROBE_MENU ok=\(ok2) res=\(res2)")
        print("PROBE_MENU_LOG \(log2)")
        print("PROBE_END simple_ok=\(ok1) simple_res=\(res1)")
        print("PROBE_END menu_ok=\(ok2) menu_res=\(res2)")
        print("PROBE_DONE")
    }
}
