import SwiftUI

/// Compact two-row top bar for the game screen.
///
/// Row 1: status chip on the left and the one primary action (Start / Stop)
/// on the right. Row 2: an evenly spaced control rail with icon + label
/// buttons (44 pt tall) for the overlay tools, Steam, game files and FPS.
/// Sheets hang off the bar, not off individual scrolling buttons.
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
        VStack(spacing: 6) {
            HStack(spacing: 8) {
                Text(model.statusLine)
                    .font(.caption.monospaced())
                    .foregroundStyle(TMNFTheme.textSecondary)
                    .lineLimit(1)
                    .truncationMode(.tail)
                    .padding(.horizontal, 10)
                    .padding(.vertical, 7)
                    .background(Capsule().fill(TMNFTheme.surfaceStrong))
                    .overlay(Capsule().stroke(TMNFTheme.stroke, lineWidth: 1))
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .accessibilityLabel("Status")

                Button {
                    if model.isGameActive {
                        model.commands.stop()
                    } else {
                        model.commands.start()
                    }
                } label: {
                    Label(model.isGameActive ? "Stop" : "Start",
                          systemImage: model.isGameActive ? "stop.fill" : "play.fill")
                        .font(.subheadline.weight(.semibold))
                        .padding(.horizontal, 12)
                }
                .buttonStyle(TMNFGamePrimaryButtonStyle(isActive: model.isGameActive))
                .accessibilityLabel(model.isGameActive ? "Stop" : "Start")
            }

            ScrollView(.horizontal, showsIndicators: false) {
                HStack(spacing: 6) {
                    railButton(inputModel.editing ? "Done" : "Edit",
                               systemImage: inputModel.editing ? "checkmark" : "slider.horizontal.3",
                               active: inputModel.editing) {
                        inputModel.setEditing(!inputModel.editing)
                    }
                    railButton("Keys", systemImage: "keyboard", active: inputModel.buttonsVisible) {
                        inputModel.buttonsVisible.toggle()
                    }
                    railButton("Type", systemImage: "text.cursor", active: inputModel.keyboardOpen) {
                        if inputModel.keyboardOpen {
                            inputModel.keyboardOpen = false
                        } else {
                            inputModel.setEditing(false)
                            inputModel.keyboardOpen = true
                        }
                    }
                    railButton("Cursor", systemImage: "cursorarrow", active: inputModel.cursorMode) {
                        inputModel.cursorMode.toggle()
                        if inputModel.cursorMode {
                            inputModel.setEditing(false)
                        }
                    }
                    railButton("Log", systemImage: "text.alignleft", active: model.showLog) {
                        model.toggleLog()
                    }
                    railButton("Sound", systemImage: "speaker.wave.2", active: false) {
                        model.runSoundTest()
                    }
                    railButton("Steam", systemImage: "gamecontroller", active: steamModel.isActive) {
                        steamModel.refreshStatus()
                        showSteamSheet = true
                    }
                    railButton("Files", systemImage: "folder", active: filesModel.isUnpacking) {
                        filesModel.refreshStatusInBackground()
                        showFilesSheet = true
                    }
                    railButton("FPS", systemImage: "speedometer", active: false) {
                        fpsModel.reload()
                        showFpsSheet = true
                    }
                }
                .padding(.vertical, 1)
            }
            .fixedSize(horizontal: false, vertical: true)
        }
        .padding(.horizontal, 8)
        .padding(.top, 6)
        .sheet(isPresented: $showSteamSheet) {
            SteamSignInSheet(model: steamModel)
        }
        .sheet(isPresented: $showFilesSheet) {
            GameFilesSheet(model: filesModel)
        }
        .sheet(isPresented: $showFpsSheet) {
            FpsCapSheet(model: fpsModel)
        }
    }

    private func railButton(
        _ title: String,
        systemImage: String,
        active: Bool,
        action: @escaping () -> Void
    ) -> some View {
        Button(action: action) {
            HStack(spacing: 5) {
                Image(systemName: systemImage)
                    .font(.caption.weight(.semibold))
                Text(title)
                    .font(.caption.weight(.semibold))
            }
            .foregroundStyle(active ? .white : TMNFTheme.textPrimary)
            .padding(.horizontal, 10)
            .frame(minHeight: TMNFTheme.minTap)
            .background(
                RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                    .fill(active ? TMNFTheme.accent.opacity(0.8) : TMNFTheme.surfaceStrong)
            )
            .overlay(
                RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                    .stroke(active ? TMNFTheme.accent : TMNFTheme.stroke, lineWidth: 1)
            )
        }
        .buttonStyle(.plain)
        .accessibilityLabel(title)
    }
}

/// Primary Start/Stop button for the game screen: blue to start, red to stop.
private struct TMNFGamePrimaryButtonStyle: ButtonStyle {
    let isActive: Bool

    func makeBody(configuration: Configuration) -> some View {
        let tint = isActive ? TMNFTheme.danger : TMNFTheme.accent
        return configuration.label
            .foregroundStyle(.white)
            .frame(minHeight: TMNFTheme.minTap)
            .background(
                RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                    .fill(tint)
            )
            .overlay(
                RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                    .stroke(tint.opacity(0.9), lineWidth: 1)
            )
            .opacity(configuration.isPressed ? 0.72 : 1)
    }
}
