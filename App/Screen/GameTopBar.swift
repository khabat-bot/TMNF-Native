import SwiftUI

/// Compact play-mode bar for the game screen.
///
/// When the top bar switch is on it shows the status chip and the single
/// primary Start/Stop action. Everything else (edit controls, FPS, game
/// files, Steam, log, diagnostics, sound, top bar toggle) lives behind the
/// Menu button. With the top bar switched off only the Menu button stays,
/// so the play area is clear unless the user asks for something.
struct GameTopBar: View {
    @ObservedObject var model: GameScreenModel
    @ObservedObject var inputModel: InputOverlayModel
    @ObservedObject var chrome: GameChromeModel
    @StateObject private var steamModel = SteamSignInModel()
    @StateObject private var filesModel = GameFilesModel()
    @StateObject private var fpsModel = FpsCapSettingsModel()
    @State private var showSteamSheet = false
    @State private var showFilesSheet = false
    @State private var showFpsSheet = false
    @State private var showDiagnostics = false

    var body: some View {
        HStack(spacing: 8) {
            if chrome.topBarVisible {
                Text(model.statusLine)
                    .font(.caption.monospaced())
                    .foregroundStyle(TMNFTheme.textSecondary)
                    .lineLimit(1)
                    .minimumScaleFactor(0.7)
                    .truncationMode(.tail)
                    .padding(.horizontal, 10)
                    .padding(.vertical, 7)
                    .background(Capsule().fill(TMNFTheme.surfaceStrong))
                    .overlay(Capsule().stroke(TMNFTheme.stroke, lineWidth: 1))
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .accessibilityLabel("Status")

                startStopButton
            } else {
                Spacer(minLength: 0)
            }

            menuButton
        }
        .padding(.horizontal, 10)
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
        .sheet(isPresented: $showDiagnostics) {
            GameDiagnosticsSheet(model: model, chrome: chrome)
        }
        .fullScreenCover(
            isPresented: Binding(
                get: { inputModel.editing },
                set: { presented in
                    if !presented && inputModel.editing {
                        inputModel.cancelEditing()
                    }
                }
            )
        ) {
            ControlLayoutEditorView(inputModel: inputModel, router: model.router)
                .interactiveDismissDisabled()
        }
    }

    // MARK: Pieces

    private var startStopButton: some View {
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
        .buttonStyle(PlayPrimaryButtonStyle(isActive: model.isGameActive))
        .accessibilityLabel(model.isGameActive ? "Stop" : "Start")
    }

    private var menuButton: some View {
        Menu {
            Button {
                inputModel.setEditing(true)
            } label: {
                Label("Edit controls", systemImage: "slider.horizontal.3")
            }
            Button {
                fpsModel.reload()
                showFpsSheet = true
            } label: {
                Label("Frame rate", systemImage: "speedometer")
            }
            Button {
                filesModel.refreshStatusInBackground()
                showFilesSheet = true
            } label: {
                Label("Game files", systemImage: "folder")
            }
            Button {
                steamModel.refreshStatus()
                showSteamSheet = true
            } label: {
                Label("Steam", systemImage: "gamecontroller")
            }
            Button {
                model.toggleLog()
            } label: {
                Label(model.showLog ? "Hide log" : "Show log", systemImage: "text.alignleft")
            }
            Button {
                showDiagnostics = true
            } label: {
                Label("Diagnostics", systemImage: "waveform.path.ecg")
            }
            Button {
                model.runSoundTest()
            } label: {
                Label("Sound test", systemImage: "speaker.wave.2")
            }
            Divider()
            Button {
                chrome.setTopBarVisible(!chrome.topBarVisible)
            } label: {
                Label(chrome.topBarVisible ? "Hide top bar" : "Show top bar",
                      systemImage: chrome.topBarVisible ? "chevron.up.square" : "chevron.down.square")
            }
        } label: {
            Label("Menu", systemImage: "ellipsis.circle.fill")
                .font(.subheadline.weight(.semibold))
                .foregroundStyle(.white)
                .padding(.horizontal, 12)
                .frame(minHeight: TMNFTheme.minTap)
                .background(
                    RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                        .fill(TMNFTheme.surfaceStrong)
                )
                .overlay(
                    RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                        .stroke(TMNFTheme.strokeStrong, lineWidth: 1)
                )
        }
        .accessibilityLabel("Menu")
    }
}

/// Primary Start/Stop button for the game screen: blue to start, red to stop.
private struct PlayPrimaryButtonStyle: ButtonStyle {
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
