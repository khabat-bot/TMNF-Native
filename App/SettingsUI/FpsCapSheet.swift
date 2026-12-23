import SwiftUI

/// Sheet allowing the user to pick the display frame rate cap and view the
/// current app version.
struct FpsCapSheet: View {
    @ObservedObject var model: FpsCapSettingsModel
    @Environment(\.dismiss) private var dismiss

    var body: some View {
        NavigationStack {
            Form {
                Section {
                    ForEach(FpsCap.allCases) { option in
                        Button {
                            model.select(option)
                        } label: {
                            HStack {
                                Text(option.label)
                                    .foregroundStyle(.primary)
                                Spacer()
                                if model.selected == option {
                                    Image(systemName: "checkmark")
                                        .font(.body.weight(.semibold))
                                        .foregroundStyle(Color.accentColor)
                                }
                            }
                            .contentShape(Rectangle())
                        }
                        .accessibilityIdentifier("fps.option.\(option.rawValue)")
                    }
                } header: {
                    Text("Frame rate cap")
                } footer: {
                    Text("Saved in app-private settings for the game layer. Default is 60 FPS.")
                }

                Section {
                    LabeledContent("Active cap", value: model.activeCapText)
                        .accessibilityIdentifier("fps.activeCap")
                    LabeledContent("Display max", value: "\(model.displayMaxFramesPerSecond) Hz")
                        .accessibilityIdentifier("fps.displayMax")
                } header: {
                    Text("Active")
                } footer: {
                    Text("Low Power Mode caps the display at 60 Hz. 90 FPS asks for 80 to 120 Hz because iPhone ProMotion has no 90 Hz rate.")
                        .accessibilityIdentifier("fps.activeNote")
                }

                Section("App") {
                    LabeledContent("Version", value: model.versionLine)
                        .accessibilityIdentifier("fps.version")
                }
            }
            .navigationTitle("FPS cap")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .confirmationAction) {
                    Button("Done") {
                        dismiss()
                    }
                }
            }
        }
        .onAppear {
            model.reload()
        }
    }
}
