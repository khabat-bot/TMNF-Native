import SwiftUI

struct ContentView: View {
    @State private var selfTest = SelfTestResult.failedRead()
    @State private var logLines: [String] = []
    @State private var didRun = false

    private var version: String {
        let short = Bundle.main.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String ?? "?"
        let build = Bundle.main.object(forInfoDictionaryKey: "CFBundleVersion") as? String ?? "?"
        return "Version \(short) (\(build))"
    }

    var body: some View {
        ZStack {
            LinearGradient(
                colors: [.black, Color(red: 0.08, green: 0.08, blue: 0.12)],
                startPoint: .top,
                endPoint: .bottom
            )
            .ignoresSafeArea()

            HStack(alignment: .top, spacing: 18) {
                VStack(alignment: .leading, spacing: 10) {
                    Text("TMNF-Native")
                        .font(.title.bold())
                        .foregroundStyle(.white)

                    Text("A native iOS port of TrackMania Nations Forever")
                        .font(.subheadline)
                        .foregroundStyle(.white.opacity(0.75))

                    Text(version)
                        .font(.callout.monospacedDigit())
                        .foregroundStyle(.white.opacity(0.9))

                    Text("Step 2: C x86 core self-test")
                        .font(.footnote)
                        .foregroundStyle(.white.opacity(0.65))

                    Spacer(minLength: 8)

                    Text("Emulator core by rstreefland (tmnf-wasm)")
                        .font(.footnote)
                        .foregroundStyle(.white.opacity(0.55))

                    Text("No web view. No game files in the repo.")
                        .font(.footnote)
                        .foregroundStyle(.white.opacity(0.55))
                }
                .frame(width: 290, alignment: .leading)

                VStack(alignment: .leading, spacing: 8) {
                    HStack(spacing: 8) {
                        Circle()
                            .fill(selfTest.passed ? Color.green : Color.red)
                            .frame(width: 10, height: 10)

                        Text(selfTest.passed ? "Self-test PASS" : "Self-test FAIL")
                            .font(.headline)
                            .foregroundStyle(.white)
                    }

                    Text(selfTest.registerLine)
                        .font(.caption.monospaced())
                        .foregroundStyle(.white.opacity(0.9))
                        .fixedSize(horizontal: false, vertical: true)

                    Text(selfTest.executionLine)
                        .font(.caption2.monospaced())
                        .foregroundStyle(.white.opacity(0.7))
                        .fixedSize(horizontal: false, vertical: true)

                    InAppLogPanel(lines: logLines)
                        .frame(maxHeight: .infinity, alignment: .top)
                }
                .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topLeading)
            }
            .padding(20)
        }
        .task {
            runSelfTestIfNeeded()
        }
    }

    private func runSelfTestIfNeeded() {
        guard !didRun else { return }
        didRun = true

        let result = NativeCore.runSelfTest()
        selfTest = result
        logLines = [
            "[launch] \(version)",
            result.logLine,
            result.detailsLine
        ]
    }
}
