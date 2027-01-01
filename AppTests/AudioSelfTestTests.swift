import XCTest
@testable import TMNFNative

final class AudioSelfTestTests: XCTestCase {
    func testSelfTestPasses() {
        let result = AudioSelfTestRunner.run()
        XCTAssertTrue(result.passed, "audio self test failed: \(result.summary)")
        XCTAssertEqual(result.sampleRate, 44100)
        XCTAssertEqual(result.sampleCount, 11025)
        XCTAssertEqual(result.format, "MONO16")
        XCTAssertEqual(result.durationSeconds, 0.25, accuracy: 0.001)
        XCTAssertTrue(result.summary.contains("PASS"), result.summary)
        XCTAssertTrue(result.summary.contains("buffer="), result.summary)
        XCTAssertFalse(result.logLines.isEmpty, "audio log is empty")
        // 0.16.8: ALC integer queries the game makes at startup must not raise
        // ALC_INVALID_ENUM (0xA003), and the session must be set to Playback so
        // the menu sound is audible with the ring/silent switch on.
        XCTAssertTrue(result.alcOk, result.logLines.joined(separator: "\n"))
        XCTAssertTrue(result.outputSetup, result.summary + "\n" + result.logLines.joined(separator: "\n"))
        XCTAssertTrue(result.logLines.contains(where: { $0.contains("output setup:") && $0.contains("category=playback") }),
                      result.logLines.joined(separator: "\n"))
        XCTAssertFalse(result.logLines.contains(where: { $0.contains("ALC error") }),
                       result.logLines.joined(separator: "\n"))
        XCTAssertTrue(result.summary.contains("alc=ok"), result.summary)
        XCTAssertTrue(result.summary.contains("output=playback"), result.summary)
        // 0.16.9: alBufferData and alGenSources(75) (plus a large batch) must
        // not hit AL_OUT_OF_MEMORY; the old 128 source pool did.
        XCTAssertTrue(result.allocOk, result.summary + "\n" + result.logLines.joined(separator: "\n"))
        XCTAssertTrue(result.summary.contains("alloc=ok"), result.summary)
        XCTAssertTrue(result.logLines.contains(where: { $0.contains("alloc test PASS") && $0.contains("ids_ok=1") }),
                      result.logLines.joined(separator: "\n"))
        XCTAssertFalse(result.logLines.contains(where: { $0.contains("AL_OUT_OF_MEMORY") }),
                       result.logLines.joined(separator: "\n"))
        // 0.16.7: when AVAudioEngine is running the play must be accepted by
        // the backend (not fall back to silent mode because the player was
        // disconnected from a stopped engine).
        if result.engineRunning {
            XCTAssertTrue(result.logLines.contains(where: { $0.contains(" start: buffer=") }),
                          result.logLines.joined(separator: "\n"))
            XCTAssertFalse(result.logLines.contains(where: { $0.contains("backend refused") }),
                           result.logLines.joined(separator: "\n"))
            XCTAssertFalse(result.logLines.contains(where: { $0.contains("play failed") }),
                           result.logLines.joined(separator: "\n"))
            XCTAssertTrue(result.outputRunning, result.summary)
            XCTAssertGreaterThan(result.outputRate, 0, result.summary)
            XCTAssertGreaterThan(result.outputChannels, 0, result.summary)
            XCTAssertTrue(result.logLines.contains(where: {
                $0.contains("AVAudioEngine running:") && $0.contains("session=playback")
            }), result.logLines.joined(separator: "\n"))
            // 0.16.76: the output limiter and the main mixer level tap are
            // installed when the engine runs (a fallback is only for a device
            // without the peak limiter unit).
            XCTAssertFalse(result.logLines.contains(where: { $0.contains("output limiter unavailable") }),
                           result.logLines.joined(separator: "\n"))
            XCTAssertFalse(result.logLines.contains(where: { $0.contains("level tap unavailable") }),
                           result.logLines.joined(separator: "\n"))
        }
        print(result.summary)
    }

    func testQueuedStreamOnlyFinishesWhenAllQueuedBuffersAreDone() {
        // 0.16.42: a backend completion must not stop a queued stream while
        // buffers remain queued; the old path stopped and restarted the menu
        // music source every second.
        var buf = [CChar](repeating: 0, count: 1024)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_audio_queue_finish_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("audio queue finish self-test PASS"), log)
        XCTAssertTrue(log.contains("mid_ok=1"), log)
        XCTAssertTrue(log.contains("end_ok=1"), log)
    }

    func testNonFiniteSourceParamsAreIgnoredAndLoopingCanToggle() {
        // 0.16.73: NaN/infinite source params must not turn into full volume
        // or invalid node values, and AL_LOOPING changes reach the backend.
        var buf = [CChar](repeating: 0, count: 1024)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_audio_source_param_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("audio source param self-test PASS"), log)
        XCTAssertTrue(log.contains("values_ok=1"), log)
        XCTAssertTrue(log.contains("loop_ok=1"), log)
        XCTAssertTrue(log.contains("finite_ok=1"), log)
    }

    func testRapidStopPlayKeepsSourceParams() {
        // 0.16.75: a source stopped and played again in the same frame keeps
        // its gain and pitch instead of playing at full volume.
        var buf = [CChar](repeating: 0, count: 1024)
        let ok = buf.withUnsafeMutableBufferPointer { ptr in
            tmnf_audio_retrigger_param_self_test(ptr.baseAddress, ptr.count)
        }
        let log = String(cString: buf)
        XCTAssertEqual(ok, 1, log)
        XCTAssertTrue(log.contains("audio retrigger self-test PASS"), log)
        XCTAssertTrue(log.contains("initial_ok=1"), log)
        XCTAssertTrue(log.contains("retrigger_ok=1"), log)
    }
}
