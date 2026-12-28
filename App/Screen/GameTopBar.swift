import SwiftUI

/// Play-mode chrome for the game screen.
///
/// Two separate, movable items are drawn over the play area:
/// * the top bar (status chip + Start/Stop) when the top bar switch is on,
/// * the Menu button with every secondary action.
/// Both use normalized centers from `GameChromeModel`, so their positions are
/// saved and the editor can drag them like the on-screen keys. Nothing here
/// covers the play area except the items themselves.
struct GameTopBar: View {
    @ObservedObject var model: GameScreenModel
    @ObservedObject var inputModel: InputOverlayModel
    @ObservedObject var chrome: GameChromeModel
    @StateObject private var steamModel = SteamSignInModel()
    @StateObject private var filesModel = GameFilesModel()
    @StateObject private var fpsModel = FpsCapSettingsModel()
    @StateObject private var resolutionModel = ResolutionSettingsModel()
    @State private var showSteamSheet = false
    @State private var showFilesSheet = false
    @State private var showFpsSheet = false
    @State private var showResolutionSheet = false
    @State private var showDiagnostics = false

    var body: some View {
        GeometryReader { geo in
            ZStack {
                if chrome.topBarVisible {
                    statusBar(width: min(geo.size.width * 0.66, 320))
                        .position(
                            x: chrome.topBarLayout.center.x * geo.size.width,
                            y: chrome.topBarLayout.center.y * geo.size.height
                        )
                }

                menuButton(side: menuSide(for: geo.size))
                    .position(
                        x: chrome.menuLayout.center.x * geo.size.width,
                        y: chrome.menuLayout.center.y * geo.size.height
                    )
            }
        }
        .sheet(isPresented: $showSteamSheet) {
            SteamSignInSheet(model: steamModel)
        }
        .sheet(isPresented: $showFilesSheet) {
            GameFilesSheet(model: filesModel)
        }
        .sheet(isPresented: $showFpsSheet) {
            FpsCapSheet(model: fpsModel)
        }
        .sheet(isPresented: $showResolutionSheet) {
            ResolutionSheet(model: resolutionModel, onResolutionChange: {
                model.restartForDisplayModeChange()
            })
        }
        .sheet(isPresented: $showDiagnostics) {
            GameDiagnosticsSheet(model: model, chrome: chrome, log: model.log)
        }
        .fullScreenCover(
            isPresented: Binding(
                get: { inputModel.editing },
                set: { presented in
                    if !presented && inputModel.editing {
                        inputModel.cancelEditing()
                        chrome.cancelEditing()
                    }
                }
            )
        ) {
            ControlLayoutEditorView(inputModel: inputModel, chrome: chrome, router: model.router)
                .interactiveDismissDisabled()
        }
    }

    // MARK: Top bar (status + Start/Stop)

    private func statusBar(width: CGFloat) -> some View {
        HStack(spacing: 8) {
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
        .frame(width: width)
        .frame(minHeight: TMNFTheme.minTap)
    }

    // MARK: Menu button

    private func menuSide(for size: CGSize) -> CGFloat {
        max(44, min(size.width, size.height) * chrome.menuLayout.size)
    }

    private func menuButton(side: CGFloat) -> some View {
        Menu {
            Button {
                inputModel.cursorMode.toggle()
                if inputModel.cursorMode {
                    inputModel.closeKeyboard()
                }
            } label: {
                Label(inputModel.cursorMode ? "Cursor mode on" : "Cursor",
                      systemImage: "cursorarrow")
            }
            Button {
                inputModel.toggleKeyboard()
            } label: {
                Label(inputModel.keyboardOpen ? "Close keyboard" : "Type",
                      systemImage: "keyboard")
            }
            Button {
                inputModel.toggleControls()
            } label: {
                Label(inputModel.controlsHidden ? "Show controls" : "Hide controls",
                      systemImage: inputModel.controlsHidden ? "eye" : "eye.slash")
            }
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
                resolutionModel.reload()
                showResolutionSheet = true
            } label: {
                Label("Resolution", systemImage: "rectangle.on.rectangle")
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
            VStack(spacing: 2) {
                Image(systemName: "ellipsis.circle.fill")
                    .font(.system(size: min(22, side * 0.36), weight: .semibold))
                Text("Menu")
                    .font(.system(size: max(9, min(12, side * 0.22)), weight: .semibold))
                    .lineLimit(1)
                    .minimumScaleFactor(0.6)
            }
            .foregroundStyle(.white)
            .frame(width: side, height: side)
            .background(
                RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                    .fill(TMNFTheme.surfaceStrong)
            )
            .overlay(
                RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                    .stroke(TMNFTheme.strokeStrong, lineWidth: 1)
            )
        }
        .opacity(chrome.menuLayout.opacity)
        .accessibilityLabel("Menu")
    }
}

/// Primary Start/Stop button: blue to start, red to stop.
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
