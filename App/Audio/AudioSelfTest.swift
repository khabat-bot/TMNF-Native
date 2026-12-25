import Foundation

/// Result of the native audio self test (440 Hz tone through the OpenAL layer).
struct AudioSelfTestResult {
    let passed: Bool
    let bufferId: UInt32
    let sourceId: UInt32
    let sampleCount: UInt32
    let sampleRate: UInt32
    let format: String
    let durationSeconds: Double
    let engineRunning: Bool
    let outputSetup: Bool
    let outputRunning: Bool
    let outputRate: Double
    let outputChannels: UInt32
    let alcOk: Bool
    let allocOk: Bool
    let summary: String
    let logLines: [String]
}

/// Swift wrapper around `tmnf_audio_self_test_run()` (see App/Audio/TMNFAudio.h).
/// The C layer logs engine start/stop, source start/stop and errors; the same
/// lines also go to the existing app log through `tmnf_win32_log_line`.
enum AudioSelfTestRunner {
    static func run() -> AudioSelfTestResult {
        guard let pointer = tmnf_audio_self_test_run() else {
            return AudioSelfTestResult(passed: false, bufferId: 0, sourceId: 0, sampleCount: 0,
                                       sampleRate: 0, format: "UNKNOWN", durationSeconds: 0,
                                       engineRunning: false, outputSetup: false,
                                       outputRunning: false, outputRate: 0,
                                       outputChannels: 0, alcOk: false, allocOk: false,
                                       summary: "Audio FAIL: self test returned no result",
                                       logLines: audioLogLines())
        }
        let result = pointer.pointee
        var summaryBuffer = result.summary
        let summary = withUnsafePointer(to: &summaryBuffer) { ptr in
            ptr.withMemoryRebound(to: CChar.self, capacity: 256) { String(cString: $0) }
        }
        return AudioSelfTestResult(
            passed: result.passed != 0,
            bufferId: result.buffer_id,
            sourceId: result.source_id,
            sampleCount: result.sample_count,
            sampleRate: result.sample_rate,
            format: formatName(result.format),
            durationSeconds: result.duration_seconds,
            engineRunning: result.engine_running != 0,
            outputSetup: result.output_setup != 0,
            outputRunning: result.output_running != 0,
            outputRate: result.output_rate,
            outputChannels: result.output_channels,
            alcOk: result.alc_ok != 0,
            allocOk: result.alloc_ok != 0,
            summary: summary,
            logLines: audioLogLines())
    }

    /// Lines currently in the audio log buffer (newest run last).
    static func audioLogLines() -> [String] {
        guard let raw = tmnf_audio_last_log() else { return [] }
        return String(cString: raw)
            .split(separator: "\n", omittingEmptySubsequences: true)
            .map(String.init)
    }

    static func formatName(_ format: UInt32) -> String {
        switch format {
        case UInt32(AL_FORMAT_MONO8): return "MONO8"
        case UInt32(AL_FORMAT_MONO16): return "MONO16"
        case UInt32(AL_FORMAT_STEREO8): return "STEREO8"
        case UInt32(AL_FORMAT_STEREO16): return "STEREO16"
        default: return "UNKNOWN"
        }
    }
}
