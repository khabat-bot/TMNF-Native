import SwiftUI

struct ContentView: View {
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

            VStack(spacing: 14) {
                Text("TMNF-Native")
                    .font(.largeTitle.bold())
                    .foregroundStyle(.white)

                Text("A native iOS port of TrackMania Nations Forever")
                    .font(.subheadline)
                    .foregroundStyle(.white.opacity(0.75))

                Text(version)
                    .font(.callout.monospacedDigit())
                    .foregroundStyle(.white.opacity(0.9))

                Spacer().frame(height: 8)

                Text("Emulator core by rstreefland (tmnf-wasm)")
                    .font(.footnote)
                    .foregroundStyle(.white.opacity(0.55))

                Text("Game runtime comes in the next steps.")
                    .font(.footnote)
                    .foregroundStyle(.white.opacity(0.55))
            }
            .multilineTextAlignment(.center)
            .padding(24)
        }
    }
}
