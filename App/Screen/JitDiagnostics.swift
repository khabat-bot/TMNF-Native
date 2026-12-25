import Foundation

/// One place that says whether the arm64 x86 JIT is on, for the diagnostics
/// screen and the startup log. The state is "On" only when the JIT is
/// compiled in, executable memory is available and it is enabled.
enum JitDiagnostics {
    static func stateText(available: Bool, enabled: Bool) -> String {
        available && enabled ? "On" : "Off"
    }

    static func startupLogLine(available: Bool, enabled: Bool) -> String {
        if available && enabled {
            return "JIT: on (arm64 x86 block JIT active)"
        }
        if available {
            return "JIT: off (available but disabled; interpreter only)"
        }
        return "JIT: off (no executable memory; interpreter only)"
    }

    static var isAvailable: Bool { x86_jit_arm64_available() != 0 }
    static var isEnabled: Bool { x86_jit_arm64_enabled() != 0 }

    static var currentStateText: String {
        stateText(available: isAvailable, enabled: isEnabled)
    }

    static var currentStartupLogLine: String {
        startupLogLine(available: isAvailable, enabled: isEnabled)
    }
}
