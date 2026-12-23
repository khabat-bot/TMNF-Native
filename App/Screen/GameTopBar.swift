import SwiftUI

/// Small top bar: the status line (bundle version and build, plus the last
/// startup line) on the left and small pill buttons on the right. Every
/// button is compact so the game view stays visible.
struct GameTopBar: View {
    @ObservedObject var model: GameScreenModel
    @ObservedObject var inputModel: InputOverlayModel
    @StateObject private var steamModel = SteamSignInModel()
    @State private var showSteamSheet = false
    @StateObject private var filesModel = GameFilesModel()
    @State private var showFilesSheet = false
    @StateObject private var fpsModel = FpsCapSettingsModel()
    @State private var showFpsSheet = false

    var body: some View {
        HStack(spacing: 5) {
            Text(model.statusLine)
                .font(.caption2.monospaced())
                .foregroundStyle(.white.opacity(0.9))
                .lineLimit(1)
                .truncationMode(.tail)
                .padding(.horizontal, 8)
                .padding(.vertical, 4)
                .background(Capsule().fill(Color.black.opacity(0.6)))
                .overlay(Capsule().stroke(Color.white.opacity(0.2), lineWidth: 1))
                .frame(maxWidth: 240, alignment: .leading)
                .layoutPriority(1)
                .accessibilityLabel("Status")

            Spacer(minLength: 4)

            ScrollView(.horizontal, showsIndicators: false) {
                HStack(spacing: 5) {
                    if model.isGameActive {
                        pill("Stop", active: true) {
                            model.commands.stop()
                        }
                    } else {
                        pill("Start", active: false) {
                            model.commands.start()
                        }
                    }
                    pill(inputModel.editing ? "Done" : "Edit", active: inputModel.editing) {
                        inputModel.setEditing(!inputModel.editing)
                    }
                    pill("Keys", active: inputModel.buttonsVisible) {
                        inputModel.buttonsVisible.toggle()
                    }
                    pill("Type", active: inputModel.keyboardOpen) {
                        if inputModel.keyboardOpen {
                            inputModel.keyboardOpen = false
                        } else {
                            inputModel.setEditing(false)
                            inputModel.keyboardOpen = true
                        }
                    }
                    pill("Cursor", active: inputModel.cursorMode) {
                        inputModel.cursorMode.toggle()
                        if inputModel.cursorMode {
                            inputModel.setEditing(false)
                        }
                    }
                    pill("Log", active: model.showLog) {
                        model.toggleLog()
                    }
                    pill("Sound", active: false) {
                        model.runSoundTest()
                    }
                    pill("Steam", active: steamModel.isActive) {
                        steamModel.refreshStatus()
                        showSteamSheet = true
                    }
                    pill("Files", active: filesModel.isUnpacking) {
                        filesModel.refreshStatusInBackground()
                        showFilesSheet = true
                    }
                    .sheet(isPresented: $showFilesSheet) {
                        GameFilesSheet(model: filesModel)
                    }
                    pill("FPS", active: false) {
                        fpsModel.reload()
                        showFpsSheet = true
                    }
                    .sheet(isPresented: $showFpsSheet) {
                        FpsCapSheet(model: fpsModel)
                    }
                }
                .padding(.vertical, 1)
            }
            .fixedSize(horizontal: false, vertical: true)
        }
        .sheet(isPresented: $showSteamSheet) {
            SteamSignInSheet(model: steamModel)
        }
    }

    private func pill(_ title: String, active: Bool, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Text(title)
                .font(.caption2.bold())
                .foregroundStyle(.white)
                .padding(.horizontal, 8)
                .padding(.vertical, 5)
                .background(
                    RoundedRectangle(cornerRadius: 7, style: .continuous)
                        .fill(active ? Color.green.opacity(0.55) : Color.black.opacity(0.6))
                )
                .overlay(
                    RoundedRectangle(cornerRadius: 7, style: .continuous)
                        .stroke(Color.white.opacity(0.3), lineWidth: 1)
                )
        }
        .buttonStyle(.plain)
        .accessibilityLabel(title)
    }
}
